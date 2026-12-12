// ESPHome glue of the remote slots: NVS behind the pure slot store, one cover
// per slot configured at runtime, entity registration at boot, the page
// actions and the list of remotes heard lately.  See somfy_slots.h.

#include "somfy_slots.h"

#ifdef USE_SOMFY_SLOTS

#include "esphome/core/application.h"
#include "esphome/core/entity_base.h"
#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"

#include <esp_random.h>
#include <nvs.h>
#include <nvs_flash.h>

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace esphome {
namespace somfy {

static const char *const TAG = "somfy.slots";

/// Remotes kept in the heard list, newest first.
static constexpr size_t HEARD_MAX = 8;
/// Rolling code a page-made counter starts from when none is given.
static constexpr uint16_t INITIAL_ROLLING_CODE = 1;
/// Highest rolling code a hand edit may set (the counter is 16 bit).
static constexpr uint32_t COUNTER_MAX = 0xFFFF;

// ===========================================================================
// NVS storage
// ===========================================================================

static SlotStorage::Read read_error(esp_err_t err) {
  return (err == ESP_ERR_NVS_NOT_FOUND) ? SlotStorage::Read::MISSING : SlotStorage::Read::FAILED;
}

SlotStorage::Read NvsSlotStorage::load_record(const std::string &name, std::vector<uint8_t> &blob) {
  nvs_handle_t handle;
  esp_err_t err = nvs_open(SlotStore::NAMESPACE, NVS_READONLY, &handle);
  if (err != ESP_OK)
    return read_error(err);
  size_t size = 0;
  err = nvs_get_blob(handle, name.c_str(), nullptr, &size);
  if (err == ESP_OK) {
    blob.resize(size);
    err = nvs_get_blob(handle, name.c_str(), blob.data(), &size);
  }
  nvs_close(handle);
  if (err != ESP_OK) {
    if (err != ESP_ERR_NVS_NOT_FOUND) {
      ESP_LOGE(TAG, "Reading record %s failed: %s", name.c_str(), esp_err_to_name(err));
    }
    return read_error(err);
  }
  return Read::FOUND;
}

bool NvsSlotStorage::save_record(const std::string &name, const std::vector<uint8_t> &blob) {
  nvs_handle_t handle;
  esp_err_t err = nvs_open(SlotStore::NAMESPACE, NVS_READWRITE, &handle);
  if (err == ESP_OK) {
    err = nvs_set_blob(handle, name.c_str(), blob.data(), blob.size());
    if (err == ESP_OK)
      err = nvs_commit(handle);
    nvs_close(handle);
  }
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Writing record %s failed: %s", name.c_str(), esp_err_to_name(err));
  }
  return err == ESP_OK;
}

bool NvsSlotStorage::erase_record(const std::string &name) {
  nvs_handle_t handle;
  esp_err_t err = nvs_open(SlotStore::NAMESPACE, NVS_READWRITE, &handle);
  if (err == ESP_OK) {
    err = nvs_erase_key(handle, name.c_str());
    if (err == ESP_ERR_NVS_NOT_FOUND)
      err = ESP_OK;
    if (err == ESP_OK)
      err = nvs_commit(handle);
    nvs_close(handle);
  }
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Erasing record %s failed: %s", name.c_str(), esp_err_to_name(err));
  }
  return err == ESP_OK;
}

SlotStorage::Read NvsSlotStorage::peek_counter(const std::string &ns, const std::string &key, uint16_t &next) {
  nvs_handle_t handle;
  esp_err_t err = nvs_open(ns.c_str(), NVS_READONLY, &handle);
  if (err != ESP_OK)
    return read_error(err);
  err = nvs_get_u16(handle, key.c_str(), &next);
  nvs_close(handle);
  if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
    ESP_LOGE(TAG, "Reading counter %s/%s failed: %s", ns.c_str(), key.c_str(), esp_err_to_name(err));
  }
  return err == ESP_OK ? Read::FOUND : read_error(err);
}

bool NvsSlotStorage::seed_counter(const std::string &ns, const std::string &key, uint16_t next) {
  nvs_handle_t handle;
  esp_err_t err = nvs_open(ns.c_str(), NVS_READWRITE, &handle);
  if (err == ESP_OK) {
    err = nvs_set_u16(handle, key.c_str(), next);
    if (err == ESP_OK)
      err = nvs_commit(handle);
    nvs_close(handle);
  }
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Writing counter %s/%s failed: %s", ns.c_str(), key.c_str(), esp_err_to_name(err));
  }
  return err == ESP_OK;
}

// ===========================================================================
// Helpers
// ===========================================================================

static void json_string(std::string &out, const std::string &value) {
  out += '"';
  for (const char c : value) {
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if (static_cast<unsigned char>(c) < 0x20) {
      char esc[8];
      snprintf(esc, sizeof(esc), "\\u%04x", static_cast<unsigned>(c));
      out += esc;
    } else {
      out += c;
    }
  }
  out += '"';
}

static void json_field(std::string &out, const char *name) {
  if (out.back() != '{')
    out += ',';
  out += '"';
  out += name;
  out += "\":";
}

/// Unsigned decimal in [min, max]; false on anything else.
static bool parse_uint(const std::string &text, uint32_t min, uint32_t max, uint32_t &out) {
  if (text.empty() || text.size() > 10)
    return false;
  for (const char c : text) {
    if (c < '0' || c > '9')
      return false;
  }
  const unsigned long value = strtoul(text.c_str(), nullptr, 10);
  if (value < min || value > max)
    return false;
  out = static_cast<uint32_t>(value);
  return true;
}

static bool parse_bool(const std::string &text, bool &out) {
  if (text == "1" || text == "true" || text == "on") {
    out = true;
    return true;
  }
  if (text == "0" || text == "false" || text == "off" || text.empty()) {
    out = false;
    return true;
  }
  return false;
}

static const char *state_name(SlotState state) {
  switch (state) {
    case SlotState::USED:
      return "used";
    case SlotState::BROKEN:
      return "broken";
    default:
      return "empty";
  }
}

static const char *operation_name(cover::CoverOperation op) {
  switch (op) {
    case cover::COVER_OPERATION_OPENING:
      return "opening";
    case cover::COVER_OPERATION_CLOSING:
      return "closing";
    default:
      return "idle";
  }
}

static uint32_t random_id() { return esp_random() & REMOTE_ID_MAX; }

// ===========================================================================
// Bank: codegen and boot
// ===========================================================================

void SomfySlotBank::add_migration(uint8_t slot, const char *label, uint32_t remote_code, const char *ns,
                                  const char *key, uint32_t open_ms, uint32_t close_ms, uint8_t repeat_count,
                                  std::vector<uint32_t> remotes) {
  Migration m{slot, SlotRecord{}};
  m.rec.protocol = SlotProtocol::RTS;
  m.rec.remote_id = remote_code;
  m.rec.label = label;
  m.rec.counter_ns = ns;
  m.rec.counter_key = key;
  m.rec.open_ms = open_ms;
  m.rec.close_ms = close_ms;
  m.rec.repeat_count = repeat_count;
  for (const uint32_t remote : remotes)
    slot_add_remote(m.rec, remote);
  this->migrations_.push_back(std::move(m));
}

void SomfySlotBank::create_slots() {
  if (this->store_ != nullptr)
    return;
  // Preferences opened NVS already; a second init is a no-op and returns
  // ESP_OK.  Anything else means the partition is unusable: never erase it
  // here, the rolling codes live there.
  const esp_err_t init = nvs_flash_init();
  if (init != ESP_OK) {
    ESP_LOGE(TAG, "nvs_flash_init: %s", esp_err_to_name(init));
  }

  this->store_ = std::make_unique<SlotStore>(this->nvs_, this->prefix_, this->iohc_, this->slot_count_);
  this->store_->load();

  for (const auto &m : this->migrations_) {
    const MigrateOutcome outcome = this->store_->migrate(m.slot, m.rec);
    const char *name = migrate_outcome_name(outcome);
    if (outcome == MigrateOutcome::MIGRATED || outcome == MigrateOutcome::ALREADY_DONE) {
      ESP_LOGI(TAG, "Migrate slot %u (%s): %s", m.slot, m.rec.label.c_str(), name);
    } else {
      ESP_LOGE(TAG, "Migrate slot %u (%s): %s", m.slot, m.rec.label.c_str(), name);
    }
    char line[128];  // "slot NN " + label (31) + ": " + the longest outcome (63)
    snprintf(line, sizeof(line), "slot %u %s: %s\n", m.slot, m.rec.label.c_str(), name);
    this->migration_report_ += line;
  }
  // The YAML entries are only needed once; keep no copy around.
  this->migrations_.clear();
  this->migrations_.shrink_to_fit();

  this->entity_names_.resize(this->slot_count_);
  this->registered_.assign(this->slot_count_, false);
  for (uint8_t i = 0; i < this->slot_count_; i++) {
    this->make_cover_(i);
    if (this->store_->state(i) != SlotState::USED)
      continue;
    auto &buf = this->entity_names_[i];
    snprintf(buf.data(), buf.size(), "%s", this->store_->record(i).label.c_str());
    const uint32_t fields = static_cast<uint32_t>(this->device_class_index_) << ENTITY_FIELD_DC_SHIFT;
    // Same object id hash as a YAML entity of this name: the HA entity and the
    // saved position of a migrated cover carry over.
    App.register_cover(this->cover_(i), buf.data(), fnv1_hash_object_id(buf.data(), strlen(buf.data())), fields);
    this->registered_[i] = true;
  }
}

void SomfySlotBank::setup() {
  for (uint8_t i = 0; i < this->slot_count_; i++) {
    this->apply_(i);
    this->cover_setup_(i);
  }
  this->set_up_ = true;
}

void SomfySlotBank::loop() {
  for (uint8_t i = 0; i < this->slot_count_; i++)
    this->cover_loop_(i);
}

void SomfySlotBank::dump_config() {
  ESP_LOGCONFIG(TAG, "Somfy %s slots: %u", this->name_, this->slot_count_);
  for (uint8_t i = 0; i < this->slot_count_; i++) {
    const SlotState state = this->store_->state(i);
    if (state == SlotState::EMPTY)
      continue;
    const SlotRecord &rec = this->store_->record(i);
    ESP_LOGCONFIG(TAG, "  slot %u: %s %s id 0x%06" PRIX32 " counter %s/%s remotes %u", i, state_name(state),
                  rec.label.c_str(), rec.remote_id, rec.counter_ns.c_str(), rec.counter_key.c_str(),
                  static_cast<unsigned>(rec.remotes.size()));
  }
  if (!this->migration_report_.empty()) {
    ESP_LOGCONFIG(TAG, "  migration:\n%s", this->migration_report_.c_str());
  }
}

// ===========================================================================
// Bank: page
// ===========================================================================

void SomfySlotBank::append_json(std::string &out) {
  out += '{';
  json_field(out, "bank");
  json_string(out, this->name_);
  json_field(out, "iohc");
  out += this->iohc_ ? "true" : "false";
  json_field(out, "reboot_needed");
  out += this->reboot_needed_ ? "true" : "false";
  json_field(out, "migration");
  json_string(out, this->migration_report_);
  json_field(out, "slots");
  out += '[';
  for (uint8_t i = 0; i < this->slot_count_; i++) {
    if (i > 0)
      out += ',';
    const SlotState state = this->store_->state(i);
    const SlotRecord &rec = this->store_->record(i);
    out += '{';
    json_field(out, "slot");
    out += std::to_string(i);
    json_field(out, "state");
    json_string(out, state_name(state));
    json_field(out, "registered");
    out += this->registered_[i] ? "true" : "false";
    if (state == SlotState::USED) {
      json_field(out, "label");
      json_string(out, rec.label);
      json_field(out, "protocol");
      json_string(out, slot_protocol_name(rec.protocol));
      json_field(out, "id");
      json_string(out, slot_hex24(rec.remote_id));
      uint16_t next = 0;
      json_field(out, "counter");
      if (this->nvs_.peek_counter(rec.counter_ns, rec.counter_key, next) == SlotStorage::Read::FOUND) {
        out += std::to_string(next);
      } else {
        out += "null";
      }
      json_field(out, "ns");
      json_string(out, rec.counter_ns);
      json_field(out, "key");
      json_string(out, rec.counter_key);
      json_field(out, "open_ms");
      out += std::to_string(rec.open_ms);
      json_field(out, "close_ms");
      out += std::to_string(rec.close_ms);
      json_field(out, "repeat");
      out += std::to_string(rec.repeat_count);
      json_field(out, "my_bp");
      out += rec.has_my_position ? std::to_string(rec.my_position_bp) : "null";
      if (this->iohc_) {
        json_field(out, "venetian");
        out += rec.venetian ? "true" : "false";
        json_field(out, "tilt_steps");
        out += std::to_string(rec.tilt_steps);
        json_field(out, "tilt_inverted");
        out += rec.tilt_inverted ? "true" : "false";
        json_field(out, "my_tilt_step");
        out += std::to_string(rec.my_tilt_step);
        json_field(out, "target_node");
        json_string(out, rec.target_node == 0 ? "" : slot_hex24(rec.target_node));
      }
      json_field(out, "remotes");
      out += '[';
      for (size_t r = 0; r < rec.remotes.size(); r++) {
        if (r > 0)
          out += ',';
        json_string(out, slot_hex24(rec.remotes[r]));
      }
      out += ']';
      const cover::Cover *c = this->cover_(i);
      json_field(out, "position");
      char pos[12];
      snprintf(pos, sizeof(pos), "%.2f", c->position);
      out += pos;
      json_field(out, "operation");
      json_string(out, operation_name(c->current_operation));
    }
    out += '}';
  }
  out += ']';
  json_field(out, "heard");
  out += '[';
  const uint32_t now = millis();
  for (size_t h = 0; h < this->heard_.size(); h++) {
    if (h > 0)
      out += ',';
    out += '{';
    json_field(out, "id");
    json_string(out, slot_hex24(this->heard_[h].id));
    json_field(out, "command");
    json_string(out, this->heard_[h].command);
    json_field(out, "age_s");
    out += std::to_string((now - this->heard_[h].last_ms) / 1000);
    out += '}';
  }
  out += "]}";
}

std::string SomfySlotBank::handle(const std::string &action, uint8_t slot, const SlotParam &param) {
  if (slot >= this->slot_count_)
    return "no such slot";
  const SlotState state = this->store_->state(slot);
  if (action == "create") {
    if (state != SlotState::EMPTY)
      return "slot is not empty";
    return this->create_(slot, param);
  }
  if (action == "delete") {
    std::string why = this->store_->remove(slot);
    if (!why.empty())
      return why;
    this->apply_(slot);
    if (this->registered_[slot])
      this->reboot_needed_ = true;
    ESP_LOGI(TAG, "Slot %u deleted", slot);
    return "";
  }
  if (state != SlotState::USED)
    return "slot is not in use";
  if (action == "update") {
    SlotRecord rec = this->store_->record(slot);
    const std::string old_label = rec.label;
    std::string why = this->update_(slot, param, false, rec);
    if (!why.empty())
      return why;
    why = this->store_->put(slot, rec);
    if (!why.empty())
      return why;
    if (rec.label != old_label)
      this->reboot_needed_ = true;
    this->apply_(slot);
    return this->seed_counter_(slot, param);
  }
  if (action == "link" || action == "unlink") {
    std::string text;
    uint32_t remote = 0;
    if (!param("remote", text) || !slot_parse_hex24(text, remote))
      return "remote must be a hex id";
    std::string why = action == "link" ? this->store_->link(slot, remote) : this->store_->unlink(slot, remote);
    if (!why.empty())
      return why;
    this->apply_(slot);
    return "";
  }
  return this->command_(slot, action);
}

void SomfySlotBank::after_restore() {
  for (uint8_t i = 0; i < this->slot_count_; i++)
    this->apply_(i);
  this->reboot_needed_ = true;
}

std::string SomfySlotBank::create_(uint8_t i, const SlotParam &param) {
  SlotRecord rec;
  rec.counter_ns = SlotStore::NAMESPACE;
  rec.counter_key = this->store_->default_counter_key(i);
  std::string why = this->new_identity_(i, param, rec);
  if (!why.empty())
    return why;
  why = this->update_(i, param, true, rec);
  if (!why.empty())
    return why;
  why = this->store_->put(i, rec);
  if (!why.empty())
    return why;
  this->apply_(i);
  this->reboot_needed_ = true;
  ESP_LOGI(TAG, "Slot %u created: %s id 0x%06" PRIX32, i, rec.label.c_str(), rec.remote_id);
  return this->seed_counter_(i, param);
}

std::string SomfySlotBank::update_(uint8_t i, const SlotParam &param, bool creating, SlotRecord &rec) {
  std::string text;
  uint32_t value = 0;
  if (param("label", text)) {
    rec.label = text;
  } else if (creating) {
    rec.label = this->default_name_(i);
  }
  if (param("open_ms", text)) {
    if (!parse_uint(text, DURATION_MS_MIN, DURATION_MS_MAX, value))
      return "open time out of range";
    rec.open_ms = value;
  }
  if (param("close_ms", text)) {
    if (!parse_uint(text, DURATION_MS_MIN, DURATION_MS_MAX, value))
      return "close time out of range";
    rec.close_ms = value;
  }
  if (param("repeat", text)) {
    if (!parse_uint(text, REPEAT_COUNT_MIN, REPEAT_COUNT_MAX, value))
      return "repeat count out of range";
    rec.repeat_count = static_cast<uint8_t>(value);
  }
  if (param("my_bp", text)) {
    // Empty clears the MY position.
    rec.has_my_position = !text.empty();
    if (rec.has_my_position) {
      if (!parse_uint(text, 0, POSITION_BP_MAX, value))
        return "MY position out of range";
      rec.my_position_bp = static_cast<uint16_t>(value);
    }
  }
  if (this->iohc_) {
    bool flag = false;
    if (param("venetian", text)) {
      if (!parse_bool(text, flag))
        return "venetian must be 0 or 1";
      rec.venetian = flag;
    }
    if (param("tilt_inverted", text)) {
      if (!parse_bool(text, flag))
        return "tilt_inverted must be 0 or 1";
      rec.tilt_inverted = flag;
    }
    if (param("tilt_steps", text)) {
      if (!parse_uint(text, 1, TILT_STEPS_MAX, value))
        return "tilt steps out of range";
      rec.tilt_steps = static_cast<uint8_t>(value);
    }
    if (param("my_tilt_step", text)) {
      if (!parse_uint(text, 0, TILT_STEPS_MAX, value))
        return "MY tilt step out of range";
      rec.my_tilt_step = static_cast<uint8_t>(value);
    }
  }
  if (param("counter", text) && !text.empty() && !parse_uint(text, 1, COUNTER_MAX, value))
    return "counter must be 1..65535";
  return slot_record_check(rec);
}

std::string SomfySlotBank::seed_counter_(uint8_t i, const SlotParam &param) {
  std::string text;
  uint32_t value = 0;
  if (!param("counter", text) || text.empty())
    return "";
  // Checked in update_; a hand edit may move the counter either way (resync).
  if (!parse_uint(text, 1, COUNTER_MAX, value))
    return "counter must be 1..65535";
  const SlotRecord &rec = this->store_->record(i);
  if (!this->nvs_.seed_counter(rec.counter_ns, rec.counter_key, static_cast<uint16_t>(value)))
    return "counter write failed";
  ESP_LOGI(TAG, "Slot %u counter set to %" PRIu32, i, value);
  return "";
}

void SomfySlotBank::note_heard_(uint32_t id, const char *command) {
  if (this->is_own_id_(id))
    return;
  for (auto it = this->heard_.begin(); it != this->heard_.end(); ++it) {
    if (it->id == id) {
      this->heard_.erase(it);
      break;
    }
  }
  this->heard_.insert(this->heard_.begin(), HeardRemote{id, command, millis()});
  if (this->heard_.size() > HEARD_MAX)
    this->heard_.pop_back();
}

bool SomfySlotBank::is_own_id_(uint32_t id) const {
  if (this->store_ == nullptr)
    return false;
  for (uint8_t i = 0; i < this->store_->count(); i++) {
    if (this->store_->state(i) == SlotState::USED && this->store_->record(i).remote_id == id)
      return true;
  }
  return false;
}

std::string SomfySlotBank::default_name_(uint8_t i) const {
  char buf[24];
  snprintf(buf, sizeof(buf), "Somfy %s %u", this->name_, static_cast<unsigned>(i + 1));
  return buf;
}

/// The remote id from the page, or a fresh one when blank.
static std::string pick_remote_id(const SlotStore &store, const SlotParam &param, uint32_t &out) {
  std::string text;
  if (param("remote_id", text) && !text.empty()) {
    if (!slot_parse_hex24(text, out))
      return "remote id must be 1 to 6 hex digits";
    return "";
  }
  out = store.fresh_remote_id(random_id);
  return out == 0 ? "no free remote id" : "";
}

// ===========================================================================
// RTS bank
// ===========================================================================

#ifdef USE_SOMFY_RTS

void SomfyRtsSlots::setup() {
  this->hub_->register_rx_callback(
      [this](const RtsDecodedFrame &frame) { this->note_heard_(frame.remote_code, rts_command_name(frame.command)); });
  SomfySlotBank::setup();
}

void SomfyRtsSlots::make_cover_(uint8_t i) {
  (void) i;
  auto cover = std::make_unique<SomfyCover>();
  cover->set_hub(this->hub_);
  cover->set_enabled(false);
  cover->set_initial_rolling_code(INITIAL_ROLLING_CODE);
  this->covers_.push_back(std::move(cover));
}

void SomfyRtsSlots::apply_(uint8_t i) {
  SomfyCover &cover = *this->covers_[i];
  const bool used = this->store_->state(i) == SlotState::USED;
  cover.clear_receive_remote_codes();
  if (!used) {
    // A placeholder counter, so the storage exists; nothing is sent from it.
    cover.set_enabled(false);
    cover.set_remote_code(0);
    cover.reconfigure_storage(SlotStore::NAMESPACE, this->store_->default_counter_key(i));
    return;
  }
  const SlotRecord &rec = this->store_->record(i);
  cover.set_remote_code(rec.remote_id);
  cover.reconfigure_storage(rec.counter_ns, rec.counter_key);
  cover.set_repeat_count(rec.repeat_count);
  cover.set_open_duration(rec.open_ms);
  cover.set_close_duration(rec.close_ms);
  for (const uint32_t remote : rec.remotes)
    cover.add_receive_remote_code(remote);
  cover.set_enabled(true);
}

std::string SomfyRtsSlots::command_(uint8_t i, const std::string &action) {
  SomfyCover &cover = *this->covers_[i];
  if (action == "prog") {
    cover.send_prog();
  } else if (action == "open") {
    cover.make_call().set_command_open().perform();
  } else if (action == "close") {
    cover.make_call().set_command_close().perform();
  } else if (action == "stop") {
    cover.make_call().set_command_stop().perform();
  } else {
    return "unknown action";
  }
  return "";
}

std::string SomfyRtsSlots::new_identity_(uint8_t i, const SlotParam &param, SlotRecord &rec) {
  (void) i;
  rec.protocol = SlotProtocol::RTS;
  return pick_remote_id(*this->store_, param, rec.remote_id);
}

#endif  // USE_SOMFY_RTS

// ===========================================================================
// io-homecontrol bank
// ===========================================================================

#ifdef USE_SOMFY_IOHC

void SomfyIohcSlots::setup() {
  this->hub_->register_rx_callback([this](const IohcDecodedPacket &pkt) {
    if (pkt.cmd == iohc_cmd::CMD_EXECUTE) {
      this->note_heard_(pkt.src_node, "EXECUTE");
    } else if (pkt.cmd == iohc_cmd::CMD_BUTTON_EVENT) {
      this->note_heard_(pkt.src_node, "BUTTON");
    }
  });
  SomfySlotBank::setup();
}

void SomfyIohcSlots::make_cover_(uint8_t i) {
  auto cover = std::make_unique<SomfyIohcCover>();
  cover->set_hub(this->hub_);
  cover->set_mode(IohcMode::MODE_1W);
  cover->set_runtime_enabled(false);
  // setup() leaves a cover without a counter disabled for good; give every
  // slot its placeholder before setup, apply_() moves it to the real one.
  cover->set_storage_namespace(SlotStore::NAMESPACE);
  cover->set_storage_key(this->store_->default_counter_key(i).c_str());
  cover->set_initial_rolling_code(INITIAL_ROLLING_CODE);
  this->covers_.push_back(std::move(cover));
}

void SomfyIohcSlots::apply_(uint8_t i) {
  SomfyIohcCover &cover = *this->covers_[i];
  const bool used = this->store_->state(i) == SlotState::USED;
  cover.runtime_clear_receive_remote_codes();
  if (!used) {
    cover.set_runtime_enabled(false);
    cover.set_remote_code(0);
    cover.reconfigure_storage(SlotStore::NAMESPACE, this->store_->default_counter_key(i).c_str(),
                              INITIAL_ROLLING_CODE);
    return;
  }
  const SlotRecord &rec = this->store_->record(i);
  cover.set_mode(rec.protocol == SlotProtocol::IOHC_2W ? IohcMode::MODE_2W : IohcMode::MODE_1W);
  cover.set_remote_code(rec.remote_id);
  cover.set_encryption_key(rec.key);
  cover.set_target_node(rec.target_node);
  cover.reconfigure_storage(rec.counter_ns.c_str(), rec.counter_key.c_str(), INITIAL_ROLLING_CODE);
  cover.set_open_duration(rec.open_ms);
  cover.set_close_duration(rec.close_ms);
  if (rec.has_my_position) {
    cover.set_my_position(rec.my_position_bp / static_cast<float>(POSITION_BP_MAX));
  } else {
    cover.clear_my_position();
  }
  cover.set_repeat_count(rec.repeat_count);
  cover.set_venetian(rec.venetian, rec.tilt_steps, rec.tilt_inverted, rec.my_tilt_step);
  for (const uint32_t remote : rec.remotes)
    cover.add_receive_remote_code(remote);
  cover.set_runtime_enabled(true);
}

std::string SomfyIohcSlots::command_(uint8_t i, const std::string &action) {
  SomfyIohcCover &cover = *this->covers_[i];
  if (action == "prog") {
    return cover.runtime_program() ? "" : "pairing failed, see the log";
  }
  if (action == "open") {
    cover.runtime_open();
  } else if (action == "close") {
    cover.runtime_close();
  } else if (action == "stop") {
    cover.runtime_stop();
  } else if (action == "my") {
    cover.runtime_my();
  } else {
    return "unknown action";
  }
  return "";
}

std::string SomfyIohcSlots::new_identity_(uint8_t i, const SlotParam &param, SlotRecord &rec) {
  (void) i;
  std::string text;
  rec.protocol = SlotProtocol::IOHC_1W;
  if (param("protocol", text) && !text.empty()) {
    if (!slot_protocol_parse(text, rec.protocol) || !this->store_->accepts(rec.protocol))
      return "protocol must be 1w or 2w";
  }
  std::string why = pick_remote_id(*this->store_, param, rec.remote_id);
  if (!why.empty())
    return why;
  if (param("encryption_key", text) && !text.empty()) {
    if (!slot_parse_key(text, rec.key))
      return "key must be 32 hex digits";
  } else if (rec.protocol == SlotProtocol::IOHC_2W) {
    return "a 2W slot needs the system key";
  } else {
    // 1W: a fresh key, handed to the motor by PROG.
    esp_fill_random(rec.key, sizeof(rec.key));
  }
  if (rec.protocol == SlotProtocol::IOHC_2W) {
    if (!param("target_node", text) || !slot_parse_hex24(text, rec.target_node))
      return "a 2W slot needs the motor's node id";
  }
  return "";
}

#endif  // USE_SOMFY_IOHC

}  // namespace somfy
}  // namespace esphome

#endif  // USE_SOMFY_SLOTS
