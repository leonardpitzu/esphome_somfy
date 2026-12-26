// Pure slot record and backup v2 codec (see somfy_record.h).
#include "somfy_record.h"

#include <algorithm>
#include <cctype>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

namespace esphome {
namespace somfy {

namespace {

// NVS blob layout version; bump on any change and keep decoding the old one.
constexpr uint8_t RECORD_MAGIC[4] = {'S', 'O', 'M', 'S'};
// v2 appends the cover type after the remotes; v1 records read as shutters.
constexpr uint8_t RECORD_VERSION = 2;
constexpr uint8_t RECORD_VERSION_V1 = 1;
constexpr uint8_t FLAG_HAS_MY = 0x01;
constexpr uint8_t FLAG_VENETIAN = 0x02;
constexpr uint8_t FLAG_TILT_INVERTED = 0x04;
constexpr uint32_t FNV_OFFSET = 2166136261u;
constexpr uint32_t FNV_PRIME = 16777619u;

// Backup column positions; every row has all of them, unused cells empty.
enum Column : size_t {
  COL_KIND,
  COL_KEY,
  COL_NAMESPACE,
  COL_ID,
  COL_COUNTER,
  COL_PROTOCOL,
  COL_SLOT,
  COL_LABEL,
  COL_ENCRYPTION_KEY,
  COL_TARGET_NODE,
  COL_OPEN_MS,
  COL_CLOSE_MS,
  COL_MY_POSITION_BP,
  COL_REPEAT_COUNT,
  COL_VENETIAN,
  COL_TILT_STEPS,
  COL_TILT_INVERTED,
  COL_MY_TILT_STEP,
  COL_REMOTES,
  COL_COVER_TYPE,
  COLUMN_COUNT,
};
constexpr const char *BACKUP_HEADER = "# somfy backup v2\n";
constexpr const char *BACKUP_COLUMNS =
    "kind,key,namespace,id,counter,protocol,slot,label,encryption_key,target_node,open_ms,close_ms,"
    "my_position_bp,repeat_count,venetian,tilt_steps,tilt_inverted,my_tilt_step,remotes,cover_type";

uint32_t fnv1a(const uint8_t *data, size_t len) {
  uint32_t hash = FNV_OFFSET;
  for (size_t i = 0; i < len; i++) {
    hash ^= data[i];
    hash *= FNV_PRIME;
  }
  return hash;
}

bool nvs_name_ok(const std::string &name) {
  if (name.empty() || name.size() > NVS_NAME_MAX)
    return false;
  for (char c : name)
    if (c <= ' ' || c > '~' || c == ',' || c == '"')
      return false;
  return true;
}

bool key_is_zero(const uint8_t (&key)[IOHC_KEY_BYTES]) {
  for (uint8_t b : key)
    if (b != 0)
      return false;
  return true;
}

// ----- blob writer / reader -----

void put_u8(std::vector<uint8_t> &out, uint8_t v) { out.push_back(v); }
void put_le(std::vector<uint8_t> &out, uint32_t v, size_t bytes) {
  for (size_t i = 0; i < bytes; i++)
    out.push_back(static_cast<uint8_t>(v >> (8 * i)));
}
void put_str(std::vector<uint8_t> &out, const std::string &s) {
  out.push_back(static_cast<uint8_t>(s.size()));
  out.insert(out.end(), s.begin(), s.end());
}

struct Reader {
  const uint8_t *data;
  size_t len;
  size_t pos{0};
  bool ok{true};

  uint32_t le(size_t bytes) {
    if (pos + bytes > len) {
      ok = false;
      return 0;
    }
    uint32_t v = 0;
    for (size_t i = 0; i < bytes; i++)
      v |= static_cast<uint32_t>(data[pos + i]) << (8 * i);
    pos += bytes;
    return v;
  }
  std::string str() {
    const size_t n = le(1);
    if (!ok || pos + n > len) {
      ok = false;
      return "";
    }
    std::string s(reinterpret_cast<const char *>(data + pos), n);
    pos += n;
    return s;
  }
};

// ----- CSV helpers -----

std::string trim(const std::string &s) {
  const size_t a = s.find_first_not_of(" \t");
  if (a == std::string::npos)
    return "";
  return s.substr(a, s.find_last_not_of(" \t") - a + 1);
}

/// Split one CSV row on commas, trimming blanks and the double quotes a
/// spreadsheet may add.  Values never contain commas or quotes (labels are
/// checked for both).
std::vector<std::string> split_csv(const std::string &line) {
  std::vector<std::string> out;
  size_t start = 0;
  while (true) {
    const size_t comma = line.find(',', start);
    std::string f = trim(line.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
    if (f.size() >= 2 && f.front() == '"' && f.back() == '"')
      f = trim(f.substr(1, f.size() - 2));
    out.push_back(f);
    if (comma == std::string::npos)
      return out;
    start = comma + 1;
  }
}

bool parse_uint(const std::string &s, int base, uint32_t max, uint32_t &out) {
  if (s.empty() || s[0] == '-' || s[0] == '+' || s[0] == ' ')
    return false;
  char *end = nullptr;
  const unsigned long v = std::strtoul(s.c_str(), &end, base);
  if (end == nullptr || *end != '\0' || v > max)
    return false;
  out = static_cast<uint32_t>(v);
  return true;
}

template<typename T> bool parse_field(const std::string &s, int base, uint32_t min, uint32_t max, T &out) {
  uint32_t v = 0;
  if (!parse_uint(s, base, max, v) || v < min)
    return false;
  out = static_cast<T>(v);
  return true;
}

bool parse_flag(const std::string &s, bool &out) {
  if (s != "0" && s != "1")
    return false;
  out = s == "1";
  return true;
}

/// Space-separated remote ids, at most SLOT_MAX_REMOTES; an empty cell is none.
bool parse_remotes(const std::string &s, std::vector<uint32_t> &out) {
  out.clear();
  size_t pos = 0;
  while (pos < s.size()) {
    const size_t space = s.find(' ', pos);
    const std::string tok = s.substr(pos, space == std::string::npos ? std::string::npos : space - pos);
    pos = space == std::string::npos ? s.size() : space + 1;
    if (tok.empty())
      continue;
    uint32_t id = 0;
    if (!slot_parse_hex24(tok, id))
      return false;
    out.push_back(id);
  }
  std::sort(out.begin(), out.end());
  return out.size() <= SLOT_MAX_REMOTES && std::adjacent_find(out.begin(), out.end()) == out.end();
}

/// The row's cells joined, padded with empty cells to COLUMN_COUNT.
std::string join_row(std::vector<std::string> cells) {
  cells.resize(COLUMN_COUNT);
  std::string out;
  for (size_t i = 0; i < cells.size(); i++) {
    if (i)
      out += ',';
    out += cells[i];
  }
  out += '\n';
  return out;
}

/// Cells this kind of row does not use must be empty, so a value typed into
/// the wrong column is reported rather than silently ignored.
bool only_used(const std::vector<std::string> &f, std::initializer_list<size_t> used) {
  for (size_t i = 0; i < f.size(); i++) {
    bool is_used = false;
    for (size_t u : used)
      is_used |= u == i;
    if (!is_used && !f[i].empty())
      return false;
  }
  return true;
}

bool parse_counter_row(const std::vector<std::string> &f, BackupCounterRow &r) {
  r.iohc = f[COL_KIND] == "iohc";
  r.key = f[COL_KEY];
  r.ns = f[COL_NAMESPACE];
  return only_used(f, {COL_KIND, COL_KEY, COL_NAMESPACE, COL_ID, COL_COUNTER}) && nvs_name_ok(r.key) &&
         nvs_name_ok(r.ns) && slot_parse_hex24(f[COL_ID], r.remote_id) &&
         (f[COL_COUNTER].empty() || parse_field(f[COL_COUNTER], 10, 1, UINT16_MAX, r.counter));
}

/// Parse a slot row into `r`; empty on success, else what is wrong.
std::string parse_slot_row(const std::vector<std::string> &f, BackupSlotRow &r) {
  SlotRecord &rec = r.rec;
  if (!slot_protocol_parse(f[COL_PROTOCOL], rec.protocol))
    return "protocol must be rts, 1w or 2w";
  if (!parse_field(f[COL_SLOT], 10, 0, SLOTS_MAX - 1u, r.slot))
    return "slot must be 0.." + std::to_string(SLOTS_MAX - 1);
  rec.counter_key = f[COL_KEY];
  rec.counter_ns = f[COL_NAMESPACE];
  rec.label = f[COL_LABEL];
  if (!slot_parse_hex24(f[COL_ID], rec.remote_id))
    return "bad id";
  if (!f[COL_COUNTER].empty() && !parse_field(f[COL_COUNTER], 10, 1, UINT16_MAX, r.counter))
    return "counter must be 1..65535 or empty";
  const bool iohc = slot_protocol_is_iohc(rec.protocol);
  if (iohc ? !slot_parse_key(f[COL_ENCRYPTION_KEY], rec.key) : !f[COL_ENCRYPTION_KEY].empty())
    return iohc ? "encryption_key must be 32 hex digits" : "encryption_key must be empty for rts";
  if (rec.protocol == SlotProtocol::IOHC_2W ? !slot_parse_hex24(f[COL_TARGET_NODE], rec.target_node)
                                            : !f[COL_TARGET_NODE].empty())
    return "target_node is required for 2w and empty otherwise";
  if (!parse_field(f[COL_OPEN_MS], 10, 0, UINT32_MAX, rec.open_ms) ||
      !parse_field(f[COL_CLOSE_MS], 10, 0, UINT32_MAX, rec.close_ms))
    return "open_ms and close_ms are required";
  rec.has_my_position = !f[COL_MY_POSITION_BP].empty();
  if (rec.has_my_position && !parse_field(f[COL_MY_POSITION_BP], 10, 0, POSITION_BP_MAX, rec.my_position_bp))
    return "my_position_bp must be 0..10000 or empty";
  if (!parse_field(f[COL_REPEAT_COUNT], 10, 0, UINT8_MAX, rec.repeat_count))
    return "repeat_count is required";
  if (!parse_flag(f[COL_VENETIAN], rec.venetian))
    return "venetian must be 0 or 1";
  if (rec.venetian) {
    if (!parse_field(f[COL_TILT_STEPS], 10, 1, TILT_STEPS_MAX, rec.tilt_steps) ||
        !parse_flag(f[COL_TILT_INVERTED], rec.tilt_inverted) ||
        !parse_field(f[COL_MY_TILT_STEP], 10, 0, TILT_STEPS_MAX, rec.my_tilt_step))
      return "a venetian slot needs tilt_steps, tilt_inverted and my_tilt_step";
  } else if (!f[COL_TILT_STEPS].empty() || !f[COL_TILT_INVERTED].empty() || !f[COL_MY_TILT_STEP].empty()) {
    return "tilt cells must be empty unless venetian is 1";
  }
  if (!parse_remotes(f[COL_REMOTES], rec.remotes))
    return "remotes must be up to " + std::to_string(SLOT_MAX_REMOTES) + " distinct hex ids";
  if (!slot_cover_type_parse(f[COL_COVER_TYPE], rec.cover_type))
    return "cover_type must be empty or a cover device class (shutter, garage, awning...)";
  return slot_record_check(rec);
}

}  // namespace

// ---------------------------------------------------------------------------
//  Record
// ---------------------------------------------------------------------------

const char *slot_protocol_name(SlotProtocol protocol) {
  switch (protocol) {
    case SlotProtocol::RTS:
      return "rts";
    case SlotProtocol::IOHC_1W:
      return "1w";
    case SlotProtocol::IOHC_2W:
      return "2w";
  }
  return "?";
}

bool slot_protocol_parse(const std::string &name, SlotProtocol &out) {
  for (SlotProtocol p : {SlotProtocol::RTS, SlotProtocol::IOHC_1W, SlotProtocol::IOHC_2W}) {
    if (name == slot_protocol_name(p)) {
      out = p;
      return true;
    }
  }
  return false;
}

bool slot_protocol_is_iohc(SlotProtocol protocol) { return protocol != SlotProtocol::RTS; }

const char *slot_cover_type_name(CoverType type) {
  switch (type) {
    case CoverType::SHUTTER:
      return "shutter";
    case CoverType::AWNING:
      return "awning";
    case CoverType::BLIND:
      return "blind";
    case CoverType::CURTAIN:
      return "curtain";
    case CoverType::SHADE:
      return "shade";
    case CoverType::GARAGE:
      return "garage";
    case CoverType::GATE:
      return "gate";
    case CoverType::DOOR:
      return "door";
    case CoverType::WINDOW:
      return "window";
  }
  return "?";
}

bool slot_cover_type_parse(const std::string &name, CoverType &out) {
  if (name.empty()) {
    out = CoverType::SHUTTER;
    return true;
  }
  for (uint8_t i = 0; i < COVER_TYPE_COUNT; i++) {
    const auto type = static_cast<CoverType>(i);
    if (name == slot_cover_type_name(type)) {
      out = type;
      return true;
    }
  }
  return false;
}

std::string slot_label_check(const std::string &label) {
  if (label.empty() || label.size() > SLOT_LABEL_MAX)
    return "label must be 1.." + std::to_string(SLOT_LABEL_MAX) + " bytes";
  if (label.front() == ' ' || label.back() == ' ')
    return "label must not start or end with a space";
  for (unsigned char c : label)
    if (c < ' ' || c == 0x7F || c == ',' || c == '"' || c == '\\')
      return "label must not contain control characters, commas, quotes or backslashes";
  return "";
}

std::string slot_record_check(const SlotRecord &rec) {
  const bool iohc = slot_protocol_is_iohc(rec.protocol);
  if (rec.protocol != SlotProtocol::RTS && rec.protocol != SlotProtocol::IOHC_1W &&
      rec.protocol != SlotProtocol::IOHC_2W)
    return "unknown protocol";
  if (static_cast<uint8_t>(rec.cover_type) >= COVER_TYPE_COUNT)
    return "unknown cover type";
  if (rec.remote_id == 0 || rec.remote_id > REMOTE_ID_MAX || (iohc && rec.remote_id == IOHC_BROADCAST_ID))
    return "remote id must be 000001..FFFFFF (and not the io-homecontrol broadcast id)";
  std::string why = slot_label_check(rec.label);
  if (!why.empty())
    return why;
  if (!nvs_name_ok(rec.counter_ns) || !nvs_name_ok(rec.counter_key))
    return "counter namespace and key must be 1..15 printable characters without spaces";
  if (rec.open_ms < DURATION_MS_MIN || rec.open_ms > DURATION_MS_MAX || rec.close_ms < DURATION_MS_MIN ||
      rec.close_ms > DURATION_MS_MAX)
    return "travel times must be " + std::to_string(DURATION_MS_MIN) + ".." + std::to_string(DURATION_MS_MAX) +
           " ms";
  if (rec.has_my_position && rec.my_position_bp > POSITION_BP_MAX)
    return "MY position must be 0..10000";
  if (rec.repeat_count < REPEAT_COUNT_MIN || rec.repeat_count > REPEAT_COUNT_MAX)
    return "repeat count must be " + std::to_string(REPEAT_COUNT_MIN) + ".." + std::to_string(REPEAT_COUNT_MAX);
  if (rec.venetian && !iohc)
    return "tilt is io-homecontrol only";
  if (rec.venetian && (rec.tilt_steps == 0 || rec.tilt_steps > TILT_STEPS_MAX || rec.my_tilt_step > rec.tilt_steps))
    return "tilt steps must be 1..254 and the MY tilt step at most that";
  if (iohc == key_is_zero(rec.key))
    return iohc ? "an io-homecontrol slot needs its key" : "an RTS slot has no key";
  const bool two_way = rec.protocol == SlotProtocol::IOHC_2W;
  if (two_way && (rec.target_node == 0 || rec.target_node > REMOTE_ID_MAX || rec.target_node == IOHC_BROADCAST_ID))
    return "a 2W slot needs its motor's node id";
  if (!two_way && rec.target_node != 0)
    return "only a 2W slot has a target node";
  if (rec.remotes.size() > SLOT_MAX_REMOTES)
    return "at most " + std::to_string(SLOT_MAX_REMOTES) + " remotes per slot";
  for (size_t i = 0; i < rec.remotes.size(); i++) {
    const uint32_t r = rec.remotes[i];
    if (r == 0 || r > REMOTE_ID_MAX || r == rec.remote_id || (i > 0 && r <= rec.remotes[i - 1]))
      return "remotes must be distinct 24-bit ids, sorted, other than the slot's own";
  }
  return "";
}

std::string slot_add_remote(SlotRecord &rec, uint32_t remote) {
  if (remote == 0 || remote > REMOTE_ID_MAX)
    return "remote id must be 000001..FFFFFF";
  if (remote == rec.remote_id)
    return "that is this slot's own id";
  auto it = std::lower_bound(rec.remotes.begin(), rec.remotes.end(), remote);
  if (it != rec.remotes.end() && *it == remote)
    return "already linked";
  if (rec.remotes.size() >= SLOT_MAX_REMOTES)
    return "at most " + std::to_string(SLOT_MAX_REMOTES) + " remotes per slot";
  rec.remotes.insert(it, remote);
  return "";
}

std::string slot_remove_remote(SlotRecord &rec, uint32_t remote) {
  auto it = std::lower_bound(rec.remotes.begin(), rec.remotes.end(), remote);
  if (it == rec.remotes.end() || *it != remote)
    return "not linked";
  rec.remotes.erase(it);
  return "";
}

std::vector<uint8_t> slot_record_encode(const SlotRecord &rec) {
  std::vector<uint8_t> out(std::begin(RECORD_MAGIC), std::end(RECORD_MAGIC));
  put_u8(out, RECORD_VERSION);
  put_u8(out, static_cast<uint8_t>(rec.protocol));
  put_le(out, rec.remote_id, 3);
  put_le(out, rec.open_ms, 4);
  put_le(out, rec.close_ms, 4);
  put_u8(out, (rec.has_my_position ? FLAG_HAS_MY : 0) | (rec.venetian ? FLAG_VENETIAN : 0) |
                  (rec.tilt_inverted ? FLAG_TILT_INVERTED : 0));
  put_le(out, rec.my_position_bp, 2);
  put_u8(out, rec.repeat_count);
  put_u8(out, rec.tilt_steps);
  put_u8(out, rec.my_tilt_step);
  out.insert(out.end(), std::begin(rec.key), std::end(rec.key));
  put_le(out, rec.target_node, 3);
  put_str(out, rec.label);
  put_str(out, rec.counter_ns);
  put_str(out, rec.counter_key);
  put_u8(out, static_cast<uint8_t>(rec.remotes.size()));
  for (uint32_t r : rec.remotes)
    put_le(out, r, 3);
  put_u8(out, static_cast<uint8_t>(rec.cover_type));
  put_le(out, fnv1a(out.data(), out.size()), 4);
  return out;
}

bool slot_record_decode(const uint8_t *data, size_t len, SlotRecord &out) {
  if (data == nullptr || len < sizeof(RECORD_MAGIC) + 5 ||
      !std::equal(std::begin(RECORD_MAGIC), std::end(RECORD_MAGIC), data))
    return false;
  Reader rd{data, len - 4};
  if (fnv1a(data, len - 4) != Reader{data + len - 4, 4}.le(4))
    return false;
  rd.pos = sizeof(RECORD_MAGIC);
  const uint32_t version = rd.le(1);
  if (version != RECORD_VERSION && version != RECORD_VERSION_V1)
    return false;
  SlotRecord rec;
  rec.protocol = static_cast<SlotProtocol>(rd.le(1));
  rec.remote_id = rd.le(3);
  rec.open_ms = rd.le(4);
  rec.close_ms = rd.le(4);
  const uint8_t flags = rd.le(1);
  rec.has_my_position = flags & FLAG_HAS_MY;
  rec.venetian = flags & FLAG_VENETIAN;
  rec.tilt_inverted = flags & FLAG_TILT_INVERTED;
  rec.my_position_bp = rd.le(2);
  rec.repeat_count = rd.le(1);
  rec.tilt_steps = rd.le(1);
  rec.my_tilt_step = rd.le(1);
  for (uint8_t &b : rec.key)
    b = rd.le(1);
  rec.target_node = rd.le(3);
  rec.label = rd.str();
  rec.counter_ns = rd.str();
  rec.counter_key = rd.str();
  const size_t count = rd.le(1);
  if (!rd.ok || count > SLOT_MAX_REMOTES)
    return false;
  for (size_t i = 0; i < count; i++)
    rec.remotes.push_back(rd.le(3));
  if (version != RECORD_VERSION_V1)
    rec.cover_type = static_cast<CoverType>(rd.le(1));
  if (!rd.ok || rd.pos != rd.len || !slot_record_check(rec).empty())
    return false;
  out = rec;
  return true;
}

std::string slot_hex24(uint32_t value) {
  char buf[9];  // 8 digits if a caller ever passes more than 24 bits
  snprintf(buf, sizeof(buf), "%06" PRIX32, value);
  return buf;
}

bool slot_parse_hex24(const std::string &text, uint32_t &out) {
  std::string s = text;
  if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
    s = s.substr(2);
  if (s.empty() || s.size() > 6)
    return false;
  for (char c : s)
    if (!std::isxdigit(static_cast<unsigned char>(c)))
      return false;
  return parse_field(s, 16, 1, REMOTE_ID_MAX, out);
}

bool slot_parse_key(const std::string &text, uint8_t (&out)[IOHC_KEY_BYTES]) {
  if (text.size() != IOHC_KEY_BYTES * 2)
    return false;
  uint8_t key[IOHC_KEY_BYTES];
  for (size_t i = 0; i < IOHC_KEY_BYTES; i++) {
    const std::string pair = text.substr(i * 2, 2);
    uint32_t byte = 0;
    if (!std::isxdigit(static_cast<unsigned char>(pair[0])) || !std::isxdigit(static_cast<unsigned char>(pair[1])) ||
        !parse_uint(pair, 16, 0xFF, byte))
      return false;
    key[i] = static_cast<uint8_t>(byte);
  }
  std::copy(std::begin(key), std::end(key), std::begin(out));
  return true;
}

std::string slot_key_hex(const uint8_t (&key)[IOHC_KEY_BYTES]) {
  std::string out;
  char buf[3];
  for (uint8_t b : key) {
    snprintf(buf, sizeof(buf), "%02X", b);
    out += buf;
  }
  return out;
}

// ---------------------------------------------------------------------------
//  Backup file
// ---------------------------------------------------------------------------

std::string somfy_backup_header() { return std::string(BACKUP_HEADER) + BACKUP_COLUMNS + "\n"; }

std::string somfy_backup_line(const BackupSlotRow &row) {
  const SlotRecord &rec = row.rec;
  const bool iohc = slot_protocol_is_iohc(rec.protocol);
  std::string remotes;
  for (uint32_t r : rec.remotes) {
    if (!remotes.empty())
      remotes += ' ';
    remotes += slot_hex24(r);
  }
  return join_row({
      "slot",
      rec.counter_key,
      rec.counter_ns,
      slot_hex24(rec.remote_id),
      row.counter == 0 ? "" : std::to_string(row.counter),
      slot_protocol_name(rec.protocol),
      std::to_string(row.slot),
      rec.label,
      iohc ? slot_key_hex(rec.key) : "",
      rec.protocol == SlotProtocol::IOHC_2W ? slot_hex24(rec.target_node) : "",
      std::to_string(rec.open_ms),
      std::to_string(rec.close_ms),
      rec.has_my_position ? std::to_string(rec.my_position_bp) : "",
      std::to_string(rec.repeat_count),
      rec.venetian ? "1" : "0",
      rec.venetian ? std::to_string(rec.tilt_steps) : "",
      rec.venetian ? (rec.tilt_inverted ? "1" : "0") : "",
      rec.venetian ? std::to_string(rec.my_tilt_step) : "",
      remotes,
      // Empty for a shutter: a backup without other types still restores on
      // firmware from before the column.
      rec.cover_type == CoverType::SHUTTER ? "" : slot_cover_type_name(rec.cover_type),
  });
}

bool somfy_backup_parse(const std::string &body, BackupFile &out, std::string &error) {
  out = BackupFile{};
  size_t pos = 0;
  int lineno = 0;
  auto fail = [&](const std::string &why) {
    error = "line " + std::to_string(lineno) + ": " + why;
    out = BackupFile{};
    return false;
  };
  while (pos <= body.size()) {
    size_t nl = body.find('\n', pos);
    if (nl == std::string::npos)
      nl = body.size();
    std::string line = body.substr(pos, nl - pos);
    pos = nl + 1;
    lineno++;
    if (!line.empty() && line.back() == '\r')
      line.pop_back();  // Windows and spreadsheet exports
    const std::string row = trim(line);
    if (row.empty() || row[0] == '#')
      continue;
    std::vector<std::string> f = split_csv(row);
    if (f[COL_KIND] == "kind")
      continue;  // a column header row, ours or an older one
    // A spreadsheet may pad a row with empty trailing cells, or drop them.
    while (f.size() > COLUMN_COUNT && f.back().empty())
      f.pop_back();
    if (f.size() > COLUMN_COUNT)
      return fail("more than " + std::to_string(COLUMN_COUNT) + " columns (" + BACKUP_COLUMNS + ")");
    f.resize(COLUMN_COUNT);
    const std::string &kind = f[COL_KIND];
    if (kind == "rts" || kind == "iohc") {
      BackupCounterRow r;
      if (!parse_counter_row(f, r))
        return fail("a " + kind + " counter row with a missing, extra or out-of-range value");
      out.counters.push_back(r);
    } else if (kind == "slot") {
      BackupSlotRow r;
      const std::string why = parse_slot_row(f, r);
      if (!why.empty())
        return fail("slot row: " + why);
      for (const BackupSlotRow &prev : out.slots) {
        if (slot_protocol_is_iohc(prev.rec.protocol) == slot_protocol_is_iohc(r.rec.protocol) && prev.slot == r.slot)
          return fail("slot " + std::to_string(r.slot) + " appears twice");
      }
      out.slots.push_back(r);
    } else {
      return fail("unknown kind '" + kind + "' (slot, or rts/iohc counter rows from older backups)");
    }
  }
  return true;
}

}  // namespace somfy
}  // namespace esphome
