// Pure slot bookkeeping (see somfy_slot_store.h).
#include "somfy_slot_store.h"

#include <cstdio>

namespace esphome {
namespace somfy {

namespace {
// Attempts at a random id before giving up; with at most 32 slots taken out
// of 16.7 million ids, more than a couple means a broken random source.
constexpr int FRESH_ID_ATTEMPTS = 64;
}  // namespace

const char *migrate_outcome_name(MigrateOutcome outcome) {
  switch (outcome) {
    case MigrateOutcome::MIGRATED:
      return "migrated";
    case MigrateOutcome::ALREADY_DONE:
      return "already migrated";
    case MigrateOutcome::SLOT_TAKEN:
      return "slot holds another remote or is unreadable, nothing written";
    case MigrateOutcome::NO_COUNTER:
      return "counter key not found in NVS (typo?), nothing written";
    case MigrateOutcome::INVALID:
      return "entry invalid or clashes with another slot, nothing written";
    case MigrateOutcome::STORAGE_ERROR:
      return "NVS error, nothing written";
  }
  return "?";
}

SlotStore::SlotStore(SlotStorage &storage, char prefix, bool iohc, uint8_t count)
    : storage_(storage), prefix_(prefix), iohc_(iohc), records_(count), states_(count, SlotState::EMPTY) {}

std::string SlotStore::record_name(uint8_t i) const {
  char buf[8];
  snprintf(buf, sizeof(buf), "%cs%02u", this->prefix_, static_cast<unsigned>(i));
  return buf;
}

std::string SlotStore::default_counter_key(uint8_t i) const {
  char buf[8];
  snprintf(buf, sizeof(buf), "%cc%02u", this->prefix_, static_cast<unsigned>(i));
  return buf;
}

void SlotStore::load() {
  for (uint8_t i = 0; i < this->count(); i++) {
    std::vector<uint8_t> blob;
    const SlotStorage::Read read = this->storage_.load_record(this->record_name(i), blob);
    this->records_[i] = SlotRecord{};
    if (read == SlotStorage::Read::MISSING) {
      this->states_[i] = SlotState::EMPTY;
    } else if (read == SlotStorage::Read::FOUND && slot_record_decode(blob.data(), blob.size(), this->records_[i]) &&
               this->accepts(this->records_[i].protocol)) {
      this->states_[i] = SlotState::USED;
    } else {
      this->records_[i] = SlotRecord{};
      this->states_[i] = SlotState::BROKEN;
    }
  }
}

std::string SlotStore::conflict_(uint8_t i, const SlotRecord &rec, const std::vector<SlotRecord> &records,
                                 const std::vector<SlotState> &states) const {
  if (!this->accepts(rec.protocol))
    return this->iohc_ ? "this hub takes io-homecontrol slots only" : "this hub takes RTS slots only";
  const std::string why = slot_record_check(rec);
  if (!why.empty())
    return why;
  for (uint8_t j = 0; j < records.size(); j++) {
    if (j == i || states[j] != SlotState::USED)
      continue;
    const SlotRecord &other = records[j];
    const std::string where = " as slot " + std::to_string(j);
    if (other.remote_id == rec.remote_id)
      return "same remote id" + where;
    if (other.counter_ns == rec.counter_ns && other.counter_key == rec.counter_key)
      return "same rolling-code counter" + where;
    if (other.label == rec.label)
      return "same label" + where;
  }
  return "";
}

std::string SlotStore::put(uint8_t i, const SlotRecord &rec) {
  if (i >= this->count())
    return "no such slot";
  const std::string why = this->conflict_(i, rec, this->records_, this->states_);
  if (!why.empty())
    return why;
  if (!this->storage_.save_record(this->record_name(i), slot_record_encode(rec)))
    return "storage write failed";
  this->records_[i] = rec;
  this->states_[i] = SlotState::USED;
  return "";
}

std::string SlotStore::remove(uint8_t i) {
  if (i >= this->count())
    return "no such slot";
  if (this->states_[i] == SlotState::EMPTY)
    return "slot is empty";
  // The counter stays: restoring this slot from a backup continues it.
  if (!this->storage_.erase_record(this->record_name(i)))
    return "storage write failed";
  this->records_[i] = SlotRecord{};
  this->states_[i] = SlotState::EMPTY;
  return "";
}

std::string SlotStore::link(uint8_t i, uint32_t remote) {
  if (i >= this->count() || this->states_[i] != SlotState::USED)
    return "slot is not in use";
  SlotRecord rec = this->records_[i];
  const std::string why = slot_add_remote(rec, remote);
  return why.empty() ? this->put(i, rec) : why;
}

std::string SlotStore::unlink(uint8_t i, uint32_t remote) {
  if (i >= this->count() || this->states_[i] != SlotState::USED)
    return "slot is not in use";
  SlotRecord rec = this->records_[i];
  const std::string why = slot_remove_remote(rec, remote);
  return why.empty() ? this->put(i, rec) : why;
}

uint32_t SlotStore::fresh_remote_id(const std::function<uint32_t()> &rng) const {
  for (int attempt = 0; attempt < FRESH_ID_ATTEMPTS; attempt++) {
    const uint32_t id = rng() & REMOTE_ID_MAX;
    if (id == 0 || id == IOHC_BROADCAST_ID)
      continue;
    bool taken = false;
    for (uint8_t j = 0; j < this->count(); j++)
      taken |= this->states_[j] == SlotState::USED && this->records_[j].remote_id == id;
    if (!taken)
      return id;
  }
  return 0;
}

MigrateOutcome SlotStore::migrate(uint8_t i, const SlotRecord &rec) {
  if (i >= this->count() || !slot_record_check(rec).empty())
    return MigrateOutcome::INVALID;
  if (this->states_[i] == SlotState::USED) {
    const SlotRecord &cur = this->records_[i];
    const bool same = cur.remote_id == rec.remote_id && cur.counter_ns == rec.counter_ns &&
                      cur.counter_key == rec.counter_key;
    return same ? MigrateOutcome::ALREADY_DONE : MigrateOutcome::SLOT_TAKEN;
  }
  if (this->states_[i] == SlotState::BROKEN)
    return MigrateOutcome::SLOT_TAKEN;
  uint16_t next = 0;
  switch (this->storage_.peek_counter(rec.counter_ns, rec.counter_key, next)) {
    case SlotStorage::Read::MISSING:
      return MigrateOutcome::NO_COUNTER;
    case SlotStorage::Read::FAILED:
      return MigrateOutcome::STORAGE_ERROR;
    case SlotStorage::Read::FOUND:
      break;
  }
  if (!this->conflict_(i, rec, this->records_, this->states_).empty())
    return MigrateOutcome::INVALID;
  return this->put(i, rec).empty() ? MigrateOutcome::MIGRATED : MigrateOutcome::STORAGE_ERROR;
}

void SlotStore::append_backup(std::string &body) {
  for (uint8_t i = 0; i < this->count(); i++) {
    if (this->states_[i] != SlotState::USED)
      continue;
    BackupSlotRow row;
    row.slot = i;
    row.rec = this->records_[i];
    uint16_t next = 0;
    if (this->storage_.peek_counter(row.rec.counter_ns, row.rec.counter_key, next) == SlotStorage::Read::FOUND)
      row.counter = next;
    body += somfy_backup_line(row);
  }
}

void SlotStore::restored_view_(const BackupFile &file, std::vector<SlotRecord> &records,
                               std::vector<SlotState> &states) const {
  records = this->records_;
  states = this->states_;
  for (const BackupSlotRow &row : file.slots) {
    if (!this->accepts(row.rec.protocol) || row.slot >= this->count())
      continue;
    records[row.slot] = row.rec;
    states[row.slot] = SlotState::USED;
  }
}

int SlotStore::find_counter_(const BackupCounterRow &row, const std::vector<SlotRecord> &records,
                             const std::vector<SlotState> &states) const {
  if (row.iohc != this->iohc_)
    return -1;
  for (uint8_t j = 0; j < records.size(); j++) {
    if (states[j] == SlotState::USED && records[j].counter_ns == row.ns && records[j].counter_key == row.key &&
        records[j].remote_id == row.remote_id)
      return j;
  }
  return -1;
}

bool SlotStore::matches_counter(const BackupFile &file, const BackupCounterRow &row) const {
  std::vector<SlotRecord> records;
  std::vector<SlotState> states;
  this->restored_view_(file, records, states);
  return this->find_counter_(row, records, states) >= 0;
}

std::string SlotStore::check_restore(const BackupFile &file) const {
  std::vector<SlotRecord> records;
  std::vector<SlotState> states;
  this->restored_view_(file, records, states);
  for (const BackupSlotRow &row : file.slots) {
    if (!this->accepts(row.rec.protocol))
      continue;
    if (row.slot >= this->count())
      return "slot " + std::to_string(row.slot) + ": this hub has " + std::to_string(this->count()) + " slots";
    const std::string why = this->conflict_(row.slot, row.rec, records, states);
    if (!why.empty())
      return "slot " + std::to_string(row.slot) + ": " + why;
  }
  return "";
}

bool SlotStore::seed_forward_(const std::string &ns, const std::string &key, uint16_t next) {
  uint16_t cur = 0;
  switch (this->storage_.peek_counter(ns, key, cur)) {
    case SlotStorage::Read::FAILED:
      return false;
    case SlotStorage::Read::FOUND:
      if (cur >= next)
        return true;  // already ahead: moving back would replay old codes
      break;
    case SlotStorage::Read::MISSING:
      break;
  }
  return this->storage_.seed_counter(ns, key, next);
}

bool SlotStore::apply_restore(const BackupFile &file, RestoreCounts &counts, std::string &error) {
  for (const BackupSlotRow &row : file.slots) {
    if (!this->accepts(row.rec.protocol))
      continue;
    if (!this->storage_.save_record(this->record_name(row.slot), slot_record_encode(row.rec))) {
      error = "storage write failed at slot " + std::to_string(row.slot);
      return false;
    }
    this->records_[row.slot] = row.rec;
    this->states_[row.slot] = SlotState::USED;
    counts.slots++;
    if (row.counter != 0) {
      if (!this->seed_forward_(row.rec.counter_ns, row.rec.counter_key, row.counter)) {
        error = "counter write failed at slot " + std::to_string(row.slot);
        return false;
      }
      counts.counters++;
    }
  }
  for (const BackupCounterRow &row : file.counters) {
    if (row.counter == 0 || this->find_counter_(row, this->records_, this->states_) < 0)
      continue;
    if (!this->seed_forward_(row.ns, row.key, row.counter)) {
      error = "counter write failed at " + row.ns + "/" + row.key;
      return false;
    }
    counts.counters++;
  }
  return true;
}

}  // namespace somfy
}  // namespace esphome
