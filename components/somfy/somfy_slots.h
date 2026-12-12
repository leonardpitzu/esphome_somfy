#pragma once

// ESPHome side of the remote slots.  One bank per hub owns the slot store
// (pure rules in somfy_slot_store.h) on NVS, one cover per slot, and the list
// of remotes heard lately for linking on the page.  The covers are the same
// SomfyCover (RTS) and SomfyIohcCover the YAML platform used, configured at
// runtime from the records.  Used slots are registered as entities at boot
// under their label; a label equal to an old YAML cover's name keeps its entity
// id and its saved position.  Edits on the page act at once on the radio side;
// a new, renamed or deleted entity needs a reboot to reach Home Assistant.
//
// Everything here runs on the main loop: the web handler hands its jobs over
// (somfy_web.h).

#include "esphome/core/defines.h"

#ifdef USE_SOMFY_SLOTS

#include "somfy_slot_store.h"
#include "esphome/core/component.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#ifdef USE_SOMFY_RTS
#include "somfy_rts.h"
#endif
#ifdef USE_SOMFY_IOHC
#include "somfy_iohc.h"
#endif

namespace esphome {
namespace somfy {

/// ESP-IDF NVS behind the slot store.
class NvsSlotStorage : public SlotStorage {
 public:
  Read load_record(const std::string &name, std::vector<uint8_t> &blob) override;
  bool save_record(const std::string &name, const std::vector<uint8_t> &blob) override;
  bool erase_record(const std::string &name) override;
  Read peek_counter(const std::string &ns, const std::string &key, uint16_t &next) override;
  bool seed_counter(const std::string &ns, const std::string &key, uint16_t next) override;
};

/// A remote heard on the air, newest first on the page.
struct HeardRemote {
  uint32_t id{0};
  std::string command;
  uint32_t last_ms{0};
};

/// Reads one request parameter; false when it is absent.
using SlotParam = std::function<bool(const char *name, std::string &value)>;

class SomfySlotBank : public Component {
 public:
  explicit SomfySlotBank(char prefix, bool iohc, const char *name) : prefix_(prefix), iohc_(iohc), name_(name) {}

  // ----- codegen -----
  void set_slot_count(uint8_t count) { this->slot_count_ = count; }
  void set_device_class_index(uint8_t index) { this->device_class_index_ = index; }
  /// Temporary: a YAML cover to move into slot `slot` on boot (see migrate:).
  void add_migration(uint8_t slot, const char *label, uint32_t remote_code, const char *ns, const char *key,
                     uint32_t open_ms, uint32_t close_ms, uint8_t repeat_count, std::vector<uint32_t> remotes);
  /// Load the records, run the migration, build the covers and register the
  /// used ones.  Called from the generated setup(), before App.setup().
  void create_slots();

  void setup() override;
  void loop() override;
  void dump_config() override;
  /// After the hub, whose RX callbacks the covers join.
  float get_setup_priority() const override { return setup_priority::DATA - 1.0f; }

  // ----- page API, main loop only -----
  const char *name() const { return this->name_; }
  SlotStore &store() { return *this->store_; }
  bool reboot_needed() const { return this->reboot_needed_; }
  void append_json(std::string &out);
  /// One page action on one slot; empty on success, else why not.
  std::string handle(const std::string &action, uint8_t slot, const SlotParam &param);
  void append_backup(std::string &body) { this->store_->append_backup(body); }
  /// Push the records to the covers after a restore.
  void after_restore();

 protected:
  // ----- protocol side -----
  virtual void make_cover_(uint8_t i) = 0;
  virtual cover::Cover *cover_(uint8_t i) = 0;
  virtual void cover_setup_(uint8_t i) = 0;
  virtual void cover_loop_(uint8_t i) = 0;
  /// Configure cover i from its record, or disable it when the slot is not used.
  virtual void apply_(uint8_t i) = 0;
  /// Radio action (prog, open, close, stop, my); empty on success.
  virtual std::string command_(uint8_t i, const std::string &action) = 0;
  /// The protocol fields of a new slot: protocol, id (given or generated), key.
  virtual std::string new_identity_(uint8_t i, const SlotParam &param, SlotRecord &rec) = 0;

  std::string create_(uint8_t i, const SlotParam &param);
  std::string update_(uint8_t i, const SlotParam &param, bool creating, SlotRecord &rec);
  std::string seed_counter_(uint8_t i, const SlotParam &param);
  void note_heard_(uint32_t id, const char *command);
  bool is_own_id_(uint32_t id) const;
  std::string default_name_(uint8_t i) const;

  char prefix_;
  bool iohc_;
  const char *name_;
  uint8_t slot_count_{0};
  uint8_t device_class_index_{0};
  NvsSlotStorage nvs_;
  std::unique_ptr<SlotStore> store_;
  struct Migration {
    uint8_t slot;
    SlotRecord rec;
  };
  std::vector<Migration> migrations_;
  std::string migration_report_;
  /// Entity names fixed at boot; the cover keeps a pointer to its buffer.
  std::vector<std::array<char, SLOT_LABEL_MAX + 1>> entity_names_;
  std::vector<bool> registered_;
  std::vector<HeardRemote> heard_;
  bool reboot_needed_{false};
  bool set_up_{false};
};

#ifdef USE_SOMFY_RTS
class SomfyRtsSlots : public SomfySlotBank {
 public:
  SomfyRtsSlots() : SomfySlotBank('r', false, "rts") {}
  void set_hub(SomfyRtsHub *hub) { this->hub_ = hub; }
  void setup() override;

 protected:
  void make_cover_(uint8_t i) override;
  cover::Cover *cover_(uint8_t i) override { return this->covers_[i].get(); }
  void cover_setup_(uint8_t i) override { this->covers_[i]->runtime_setup(); }
  void cover_loop_(uint8_t i) override { this->covers_[i]->runtime_loop(); }
  void apply_(uint8_t i) override;
  std::string command_(uint8_t i, const std::string &action) override;
  std::string new_identity_(uint8_t i, const SlotParam &param, SlotRecord &rec) override;

  SomfyRtsHub *hub_{nullptr};
  std::vector<std::unique_ptr<SomfyCover>> covers_;
};
#endif

#ifdef USE_SOMFY_IOHC
class SomfyIohcSlots : public SomfySlotBank {
 public:
  SomfyIohcSlots() : SomfySlotBank('i', true, "iohc") {}
  void set_hub(SomfyIohcHub *hub) { this->hub_ = hub; }
  void setup() override;

 protected:
  void make_cover_(uint8_t i) override;
  cover::Cover *cover_(uint8_t i) override { return this->covers_[i].get(); }
  void cover_setup_(uint8_t i) override { this->covers_[i]->runtime_setup(); }
  void cover_loop_(uint8_t i) override { this->covers_[i]->runtime_loop(); }
  void apply_(uint8_t i) override;
  std::string command_(uint8_t i, const std::string &action) override;
  std::string new_identity_(uint8_t i, const SlotParam &param, SlotRecord &rec) override;

  SomfyIohcHub *hub_{nullptr};
  std::vector<std::unique_ptr<SomfyIohcCover>> covers_;
};
#endif

}  // namespace somfy
}  // namespace esphome

#endif  // USE_SOMFY_SLOTS
