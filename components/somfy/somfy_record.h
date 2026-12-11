#pragma once

// Pure logic of the v2 backup file: what a somfy node keeps across reboots, as
// editable CSV text.  No ESP-IDF or ESPHome here, so tests/cpp runs it on the
// host.  Aligned with esphome_nice's nice_remote and esphome_electra's
// electra_record: same header comment line, same CSV rules (blanks, quotes,
// CRLF and padded rows tolerated), whole body checked before anything is used.
//
// One file covers every kind of state on the node, one row each:
//   rts    a YAML RTS cover's rolling-code stream (its identity is in YAML)
//   iohc   a YAML io-homecontrol cover's stream (identity in YAML too)
//   slot   a managed io-homecontrol slot: the whole controller identity,
//          AES key included in plain hex (the file is a secret)
//   alias  a managed receive-only remote alias: remote code -> controller ids

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace esphome {
namespace somfy {

/// NVS limit for keys and namespace names.
constexpr size_t NVS_NAME_MAX = 15;
/// io-homecontrol node ids and remote codes are 24-bit.
constexpr uint32_t NODE_ID_MAX = 0x00FFFFFF;
/// AES-128 controller key.
constexpr size_t IOHC_KEY_BYTES = 16;
/// Managed slots and the controller ids one alias can name (both 32 today).
constexpr uint8_t BACKUP_MAX_SLOTS = 32;
/// Basis points of travel: 10000 is fully open.
constexpr uint16_t POSITION_BP_MAX = 10000;
/// Travel times share a 24-bit field with the MY tilt step in the record.
constexpr uint32_t DURATION_MS_MAX = 0x00FFFFFF;
/// Venetian tilt detents, as the manager's venetian action accepts them.
constexpr uint8_t TILT_STEPS_MAX = 254;

enum class CounterKind : uint8_t { RTS, IOHC };

/// A YAML cover's rolling-code stream.  `counter` is the next code to send;
/// an empty cell (unreadable on backup) means nothing to restore.
struct CounterRow {
  CounterKind kind{CounterKind::RTS};
  std::string key;
  std::string ns;
  uint32_t remote_code{0};
  bool has_counter{false};
  uint16_t counter{0};
};

enum class SlotState : uint8_t { ACTIVE, ARCHIVED };

/// A managed slot, decoded from its packed record into editable columns.
struct SlotRow {
  uint8_t slot{0};
  uint32_t node_id{0};
  uint8_t encryption_key[IOHC_KEY_BYTES]{};
  SlotState state{SlotState::ACTIVE};
  uint32_t physical_remote{0};  ///< 0: none (an empty cell)
  uint32_t open_ms{0};
  uint32_t close_ms{0};
  uint16_t my_position_bp{0};
  uint8_t repeat_count{0};
  bool venetian{false};  ///< the three tilt fields are empty cells when false
  uint8_t tilt_steps{0};  ///< 1..TILT_STEPS_MAX
  bool tilt_inverted{false};
  uint8_t my_tilt_step{0};  ///< 0..tilt_steps
  uint16_t counter{0};  ///< next rolling code 1..65535; 0 (unreadable) is an empty cell,
                        ///< which a restore rejects
};

/// A receive-only physical remote and the controller ids it drives.
struct AliasRow {
  uint32_t remote_code{0};
  std::vector<uint32_t> node_ids;
};

struct BackupFile {
  std::vector<CounterRow> counters;
  std::vector<SlotRow> slots;
  std::vector<AliasRow> aliases;
};

extern const char *const SOMFY_BACKUP_HEADER;

std::string somfy_counter_line(const CounterRow &row);
std::string somfy_slot_line(const SlotRow &row);
/// `index` is the alias record's storage position (alias00..alias31).
std::string somfy_alias_line(uint8_t index, const AliasRow &row);

/// Parse a whole backup body.  Every line is checked; on the first bad one this
/// returns false with `error` set and `out` empty.
bool somfy_backup_parse(const std::string &body, BackupFile &out, std::string &error);

/// The managed-slot side of a backup, implemented by somfy_iohc_manager so the
/// web backup in this component needs no dependency on it.  Every call runs on
/// the main loop.
class ManagedBackupSource {
 public:
  /// Empty when backup or restore may run now, else the reason it may not
  /// (a move, swap, transfer or pairing in progress).
  virtual std::string backup_blocked() = 0;
  /// Append the ACTIVE and ARCHIVED slots and every alias, in storage order.
  virtual void append_backup(std::string &body) = 0;
  /// Check the slot and alias rows against what is stored; writes nothing.
  virtual bool check_restore(const BackupFile &file, std::string &error) const = 0;
  /// Write the slot and alias rows; call only after check_restore passed.
  virtual bool apply_restore(const BackupFile &file, std::string &error) = 0;

 protected:
  ~ManagedBackupSource() = default;
};

}  // namespace somfy
}  // namespace esphome
