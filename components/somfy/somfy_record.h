#pragma once

// Pure logic of a remote slot: the record kept in NVS, its checks, and its row
// in the v2 backup file.  No ESP-IDF or ESPHome here, so tests/cpp runs it on
// the host.
//
// A slot is one virtual remote the node transmits as (RTS, io-homecontrol 1W or
// 2W) plus everything that used to live in YAML: the label (the entity name),
// travel times, MY and tilt, and the physical remotes it follows.  The rolling
// code is not in the record: the record names an NVS counter (namespace + key),
// so a slot moved over from a YAML cover keeps writing the counter it always did.
//
// The backup file keeps the header and the first five columns of the v2 file
// the YAML covers wrote (kind,key,namespace,id,counter), so an old backup still
// restores the counters of the slots it matches.  Same CSV rules as
// esphome_nice and esphome_electra: blanks, quotes, CRLF and padded rows are
// tolerated, and the whole body is checked before anything is used.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace esphome {
namespace somfy {

/// NVS limit for keys and namespace names.
constexpr size_t NVS_NAME_MAX = 15;
/// RTS remote codes and io-homecontrol node ids are 24-bit.
constexpr uint32_t REMOTE_ID_MAX = 0x00FFFFFF;
/// io-homecontrol broadcast address; never a controller id.
constexpr uint32_t IOHC_BROADCAST_ID = 0x00003F;
/// AES-128 controller key (1W) or system key (2W).
constexpr size_t IOHC_KEY_BYTES = 16;
/// Physical remotes one slot follows; a group channel counts as one.
constexpr size_t SLOT_MAX_REMOTES = 8;
/// Longest label in bytes; it becomes the entity name.
constexpr size_t SLOT_LABEL_MAX = 31;
/// Slots per hub.
constexpr uint8_t SLOTS_MAX = 32;
/// Basis points of travel: 10000 is fully open.
constexpr uint16_t POSITION_BP_MAX = 10000;
/// Travel time bounds; a typo of a zero too many fails rather than freezes.
constexpr uint32_t DURATION_MS_MIN = 1000;
constexpr uint32_t DURATION_MS_MAX = 600000;
/// Frame repeats per press; each RTS repeat blocks the loop ~140 ms.
constexpr uint8_t REPEAT_COUNT_MIN = 1;
constexpr uint8_t REPEAT_COUNT_MAX = 20;
/// Venetian tilt detents.
constexpr uint8_t TILT_STEPS_MAX = 254;

enum class SlotProtocol : uint8_t { RTS = 0, IOHC_1W = 1, IOHC_2W = 2 };

/// What the slot drives: the entity's Home Assistant device class.  Shutter is
/// the default and what every record written before this field reads as.
enum class CoverType : uint8_t {
  SHUTTER = 0,
  AWNING = 1,
  BLIND = 2,
  CURTAIN = 3,
  SHADE = 4,
  GARAGE = 5,
  GATE = 6,
  DOOR = 7,
  WINDOW = 8,
};
constexpr uint8_t COVER_TYPE_COUNT = 9;

struct SlotRecord {
  SlotProtocol protocol{SlotProtocol::RTS};
  uint32_t remote_id{0};
  std::string label;
  std::string counter_ns;
  std::string counter_key;
  uint32_t open_ms{30000};
  uint32_t close_ms{30000};
  bool has_my_position{false};
  uint16_t my_position_bp{5000};
  uint8_t repeat_count{4};
  bool venetian{false};
  uint8_t tilt_steps{12};
  bool tilt_inverted{false};
  uint8_t my_tilt_step{6};
  uint8_t key[IOHC_KEY_BYTES]{};  ///< io-homecontrol only; all zero for RTS
  uint32_t target_node{0};        ///< 2W only
  std::vector<uint32_t> remotes;  ///< sorted, unique
  CoverType cover_type{CoverType::SHUTTER};
};

const char *slot_protocol_name(SlotProtocol protocol);
bool slot_protocol_parse(const std::string &name, SlotProtocol &out);
bool slot_protocol_is_iohc(SlotProtocol protocol);

/// The Home Assistant device class name ("shutter", "garage"...).
const char *slot_cover_type_name(CoverType type);
/// Empty text is a shutter, as in a backup written before the column existed.
bool slot_cover_type_parse(const std::string &name, CoverType &out);

/// Empty when `rec` may be stored, else why not.
std::string slot_record_check(const SlotRecord &rec);
/// Label rules alone (the page edits it on its own).
std::string slot_label_check(const std::string &label);

/// Add or remove a followed remote; empty on success, else why not.
std::string slot_add_remote(SlotRecord &rec, uint32_t remote);
std::string slot_remove_remote(SlotRecord &rec, uint32_t remote);

/// The NVS blob: magic, version, fields, FNV-1a checksum.
std::vector<uint8_t> slot_record_encode(const SlotRecord &rec);
/// False on a bad magic, version, length or checksum, or a record that fails
/// slot_record_check.
bool slot_record_decode(const uint8_t *data, size_t len, SlotRecord &out);

/// "088335" style, as the backup file and the page write ids.
std::string slot_hex24(uint32_t value);
/// 1..REMOTE_ID_MAX in hex, with or without a 0x prefix.
bool slot_parse_hex24(const std::string &text, uint32_t &out);
/// 32 hex digits.
bool slot_parse_key(const std::string &text, uint8_t (&out)[IOHC_KEY_BYTES]);
std::string slot_key_hex(const uint8_t (&key)[IOHC_KEY_BYTES]);

// ---------------------------------------------------------------------------
//  Backup file
// ---------------------------------------------------------------------------

/// A whole slot.  `counter` is the next rolling code; 0 (unreadable on backup,
/// or an empty cell) means none to restore.
struct BackupSlotRow {
  uint8_t slot{0};
  uint16_t counter{0};
  SlotRecord rec;
};

/// A counter row of the YAML-cover era (kind rts or iohc): it seeds the slot
/// that uses the same counter and the same remote id.
struct BackupCounterRow {
  bool iohc{false};
  std::string ns;
  std::string key;
  uint32_t remote_id{0};
  uint16_t counter{0};
};

struct BackupFile {
  std::vector<BackupSlotRow> slots;
  std::vector<BackupCounterRow> counters;
};

/// Header and column line every backup starts with.
std::string somfy_backup_header();
std::string somfy_backup_line(const BackupSlotRow &row);
/// Parse a whole body.  Every line is checked; on the first bad one this
/// returns false with `error` set and `out` empty.
bool somfy_backup_parse(const std::string &body, BackupFile &out, std::string &error);

}  // namespace somfy
}  // namespace esphome
