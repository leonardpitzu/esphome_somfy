#pragma once

// Pure bookkeeping of one hub's remote slots: which slots hold a record, the
// rules that keep them consistent (one id, one counter and one label per
// slot), the one-time migration from YAML covers, and backup and restore.
// Storage is injected (SlotStorage), so tests/cpp runs all of it on the host
// with a fake; the ESPHome glue in somfy_slots.* owns the covers and the radio.
//
// Safety rules, because a rolling code that moves backwards or a record that is
// overwritten by accident can cost a re-pairing on a ladder:
//  - a record that cannot be read is BROKEN and never rewritten automatically;
//  - migration only fills an EMPTY slot, and only when the counter it points at
//    already exists, so a typo in a storage key can never restart at code 1;
//  - restore validates the whole file first and never moves a counter back.

#include "somfy_record.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace esphome {
namespace somfy {

/// The NVS reads and writes the store needs.
class SlotStorage {
 public:
  enum class Read : uint8_t { FOUND, MISSING, FAILED };

  virtual Read load_record(const std::string &name, std::vector<uint8_t> &blob) = 0;
  virtual bool save_record(const std::string &name, const std::vector<uint8_t> &blob) = 0;
  virtual bool erase_record(const std::string &name) = 0;
  /// The next rolling code stored under ns/key.
  virtual Read peek_counter(const std::string &ns, const std::string &key, uint16_t &next) = 0;
  virtual bool seed_counter(const std::string &ns, const std::string &key, uint16_t next) = 0;

 protected:
  ~SlotStorage() = default;
};

enum class SlotState : uint8_t { EMPTY, USED, BROKEN };

enum class MigrateOutcome : uint8_t {
  MIGRATED,       ///< record written, pointing at the existing counter
  ALREADY_DONE,   ///< the slot already holds this remote on this counter
  SLOT_TAKEN,     ///< the slot holds something else (or is unreadable)
  NO_COUNTER,     ///< the counter key does not exist: likely a typo
  INVALID,        ///< the entry fails the record rules or clashes with another slot
  STORAGE_ERROR,  ///< NVS read or write failed
};

const char *migrate_outcome_name(MigrateOutcome outcome);

/// What a restore wrote, for the message on the page.
struct RestoreCounts {
  size_t slots{0};
  size_t counters{0};
};

class SlotStore {
 public:
  /// NVS namespace of the records and of the counters of slots made on the page.
  static constexpr const char *NAMESPACE = "somfy_slots";

  /// `prefix` names the records ('r' -> rs00.., 'i' -> is00..); `iohc` picks
  /// the protocol family this hub accepts.
  SlotStore(SlotStorage &storage, char prefix, bool iohc, uint8_t count);

  /// Read every record; unreadable ones become BROKEN.
  void load();

  uint8_t count() const { return static_cast<uint8_t>(this->records_.size()); }
  bool iohc() const { return this->iohc_; }
  bool accepts(SlotProtocol protocol) const { return slot_protocol_is_iohc(protocol) == this->iohc_; }
  SlotState state(uint8_t i) const { return this->states_[i]; }
  const SlotRecord &record(uint8_t i) const { return this->records_[i]; }
  std::string record_name(uint8_t i) const;
  /// Counter key for a slot made on the page ("rc03").
  std::string default_counter_key(uint8_t i) const;

  /// Store `rec` in slot i (new or replacing); empty on success, else why not.
  std::string put(uint8_t i, const SlotRecord &rec);
  std::string remove(uint8_t i);
  std::string link(uint8_t i, uint32_t remote);
  std::string unlink(uint8_t i, uint32_t remote);

  /// A free id: 24-bit, non-zero, not the broadcast id, not used by a slot.
  /// 0 when `rng` keeps returning taken ids.
  uint32_t fresh_remote_id(const std::function<uint32_t()> &rng) const;

  /// One-time migration of a YAML cover into slot i.
  MigrateOutcome migrate(uint8_t i, const SlotRecord &rec);

  /// Append a row per used slot, with its counter (empty when unreadable).
  void append_backup(std::string &body);
  /// True when a counter row names one of this store's slots (after `file`'s
  /// slot rows are applied).
  bool matches_counter(const BackupFile &file, const BackupCounterRow &row) const;
  /// Check the rows for this family; writes nothing.  Empty or why not.
  std::string check_restore(const BackupFile &file) const;
  /// Write them; only call after check_restore passed.  False on a storage
  /// failure, with `error` set.
  bool apply_restore(const BackupFile &file, RestoreCounts &counts, std::string &error);

 protected:
  /// Why `rec` cannot sit in slot i next to the others in `records`/`states`.
  std::string conflict_(uint8_t i, const SlotRecord &rec, const std::vector<SlotRecord> &records,
                        const std::vector<SlotState> &states) const;
  /// The records and states as they would be after the file's slot rows.
  void restored_view_(const BackupFile &file, std::vector<SlotRecord> &records, std::vector<SlotState> &states) const;
  int find_counter_(const BackupCounterRow &row, const std::vector<SlotRecord> &records,
                    const std::vector<SlotState> &states) const;
  /// Raise the counter to `next` if it is behind; never lowers it.
  bool seed_forward_(const std::string &ns, const std::string &key, uint16_t next);

  SlotStorage &storage_;
  char prefix_;
  bool iohc_;
  std::vector<SlotRecord> records_;
  std::vector<SlotState> states_;
};

}  // namespace somfy
}  // namespace esphome
