// Pure backup v2 codec (see somfy_record.h).
#include "somfy_record.h"

#include <cinttypes>
#include <cstdio>
#include <cstdlib>

namespace esphome {
namespace somfy {

namespace {

// Column positions; every row has all of them, unused cells empty.
enum Column : size_t {
  COL_KIND,
  COL_KEY,
  COL_NAMESPACE,
  COL_ID,
  COL_COUNTER,
  COL_ENCRYPTION_KEY,
  COL_STATE,
  COL_PHYSICAL_REMOTE,
  COL_OPEN_MS,
  COL_CLOSE_MS,
  COL_MY_POSITION_BP,
  COL_REPEAT_COUNT,
  COL_VENETIAN,
  COL_TILT_STEPS,
  COL_TILT_INVERTED,
  COL_MY_TILT_STEP,
  COL_NODES,
  COLUMN_COUNT,
};
constexpr const char *BACKUP_COLUMNS =
    "kind,key,namespace,id,counter,encryption_key,state,physical_remote,open_ms,close_ms,"
    "my_position_bp,repeat_count,venetian,tilt_steps,tilt_inverted,my_tilt_step,nodes";
// Where managed slots and aliases live in NVS; their key column names the record.
constexpr const char *MANAGER_NAMESPACE = "somfy_mgr";
constexpr const char *SLOT_KEY_PREFIX = "slot";
constexpr const char *ALIAS_KEY_PREFIX = "alias";

std::string trim(const std::string &s) {
  const size_t a = s.find_first_not_of(" \t");
  if (a == std::string::npos)
    return "";
  return s.substr(a, s.find_last_not_of(" \t") - a + 1);
}

/// Split one CSV row on commas, trimming blanks and the double quotes a
/// spreadsheet may add.  Keys and values never contain commas or quotes.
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

bool parse_key(const std::string &s, uint8_t (&out)[IOHC_KEY_BYTES]) {
  if (s.size() != IOHC_KEY_BYTES * 2)
    return false;
  for (size_t i = 0; i < IOHC_KEY_BYTES; i++) {
    uint32_t byte = 0;
    if (!parse_uint(s.substr(i * 2, 2), 16, 0xFF, byte))
      return false;
    out[i] = static_cast<uint8_t>(byte);
  }
  return true;
}

/// "<prefix>NN" with NN < limit, as the manager names its NVS records.
bool parse_indexed_key(const std::string &s, const char *prefix, uint8_t limit, uint8_t &out) {
  const std::string p(prefix);
  return s.size() == p.size() + 2 && s.compare(0, p.size(), p) == 0 &&
         parse_field(s.substr(p.size()), 10, 0, limit - 1u, out);
}

/// Space-separated controller ids, 1..BACKUP_MAX_SLOTS of them, no repeats.
bool parse_nodes(const std::string &s, std::vector<uint32_t> &out) {
  out.clear();
  size_t pos = 0;
  while (pos < s.size()) {
    const size_t space = s.find(' ', pos);
    const std::string tok = s.substr(pos, space == std::string::npos ? std::string::npos : space - pos);
    pos = space == std::string::npos ? s.size() : space + 1;
    if (tok.empty())
      continue;
    uint32_t node = 0;
    if (!parse_field(tok, 16, 1, NODE_ID_MAX, node))
      return false;
    for (uint32_t prev : out)
      if (prev == node)
        return false;
    out.push_back(node);
  }
  return !out.empty() && out.size() <= BACKUP_MAX_SLOTS;
}

std::string hex24(uint32_t v) {
  char buf[9];  // 8 digits if a caller ever passes more than 24 bits
  snprintf(buf, sizeof(buf), "%06" PRIX32, v);
  return buf;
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

bool parse_counter_row(const std::vector<std::string> &f, CounterRow &r) {
  r.kind = f[COL_KIND] == "rts" ? CounterKind::RTS : CounterKind::IOHC;
  r.key = f[COL_KEY];
  r.ns = f[COL_NAMESPACE];
  r.has_counter = !f[COL_COUNTER].empty();
  return only_used(f, {COL_KIND, COL_KEY, COL_NAMESPACE, COL_ID, COL_COUNTER}) && !r.key.empty() &&
         !r.ns.empty() && r.key.size() <= NVS_NAME_MAX && r.ns.size() <= NVS_NAME_MAX &&
         parse_field(f[COL_ID], 16, 1, NODE_ID_MAX, r.remote_code) &&
         (!r.has_counter || parse_field(f[COL_COUNTER], 10, 1, UINT16_MAX, r.counter));
}

/// Tilt cells only for a Venetian slot, as the manager's venetian action
/// clears them all when tilt is turned off.
bool parse_tilt(const std::vector<std::string> &f, SlotRow &r) {
  if (!parse_flag(f[COL_VENETIAN], r.venetian))
    return false;
  if (!r.venetian)
    return f[COL_TILT_STEPS].empty() && f[COL_TILT_INVERTED].empty() && f[COL_MY_TILT_STEP].empty();
  return parse_field(f[COL_TILT_STEPS], 10, 1, TILT_STEPS_MAX, r.tilt_steps) &&
         parse_flag(f[COL_TILT_INVERTED], r.tilt_inverted) &&
         parse_field(f[COL_MY_TILT_STEP], 10, 0, r.tilt_steps, r.my_tilt_step);
}

bool parse_slot_row(const std::vector<std::string> &f, SlotRow &r) {
  const std::string &state = f[COL_STATE];
  if (state != "active" && state != "archived")
    return false;
  r.state = state == "active" ? SlotState::ACTIVE : SlotState::ARCHIVED;
  r.physical_remote = 0;
  return only_used(f, {COL_KIND, COL_KEY, COL_NAMESPACE, COL_ID, COL_COUNTER, COL_ENCRYPTION_KEY, COL_STATE,
                       COL_PHYSICAL_REMOTE, COL_OPEN_MS, COL_CLOSE_MS, COL_MY_POSITION_BP, COL_REPEAT_COUNT,
                       COL_VENETIAN, COL_TILT_STEPS, COL_TILT_INVERTED, COL_MY_TILT_STEP}) &&
         parse_indexed_key(f[COL_KEY], SLOT_KEY_PREFIX, BACKUP_MAX_SLOTS, r.slot) &&
         f[COL_NAMESPACE] == MANAGER_NAMESPACE && parse_field(f[COL_ID], 16, 1, NODE_ID_MAX, r.node_id) &&
         parse_field(f[COL_COUNTER], 10, 1, UINT16_MAX, r.counter) &&
         parse_key(f[COL_ENCRYPTION_KEY], r.encryption_key) &&
         (f[COL_PHYSICAL_REMOTE].empty() || parse_field(f[COL_PHYSICAL_REMOTE], 16, 1, NODE_ID_MAX, r.physical_remote)) &&
         parse_field(f[COL_OPEN_MS], 10, 0, DURATION_MS_MAX, r.open_ms) &&
         parse_field(f[COL_CLOSE_MS], 10, 0, DURATION_MS_MAX, r.close_ms) &&
         parse_field(f[COL_MY_POSITION_BP], 10, 0, POSITION_BP_MAX, r.my_position_bp) &&
         parse_field(f[COL_REPEAT_COUNT], 10, 1, UINT8_MAX, r.repeat_count) &&
         parse_tilt(f, r);
}

bool parse_alias_row(const std::vector<std::string> &f, AliasRow &r) {
  uint8_t index = 0;
  return only_used(f, {COL_KIND, COL_KEY, COL_NAMESPACE, COL_ID, COL_NODES}) &&
         parse_indexed_key(f[COL_KEY], ALIAS_KEY_PREFIX, BACKUP_MAX_SLOTS, index) &&
         f[COL_NAMESPACE] == MANAGER_NAMESPACE && parse_field(f[COL_ID], 16, 1, NODE_ID_MAX, r.remote_code) &&
         parse_nodes(f[COL_NODES], r.node_ids);
}

/// Duplicates inside one file: the same stream, slot, controller or remote twice.
std::string find_duplicate(const BackupFile &file) {
  for (size_t i = 0; i < file.counters.size(); i++)
    for (size_t j = 0; j < i; j++)
      if (file.counters[i].key == file.counters[j].key && file.counters[i].ns == file.counters[j].ns)
        return "the same key twice (" + file.counters[i].ns + "/" + file.counters[i].key + ")";
  for (size_t i = 0; i < file.slots.size(); i++)
    for (size_t j = 0; j < i; j++) {
      if (file.slots[i].slot == file.slots[j].slot)
        return "the same slot twice";
      if (file.slots[i].node_id == file.slots[j].node_id)
        return "the same controller id in two slots (" + hex24(file.slots[i].node_id) + ")";
    }
  for (size_t i = 0; i < file.aliases.size(); i++)
    for (size_t j = 0; j < i; j++)
      if (file.aliases[i].remote_code == file.aliases[j].remote_code)
        return "the same alias remote twice (" + hex24(file.aliases[i].remote_code) + ")";
  return "";
}

}  // namespace

// Ids, remote codes and the key in hex; counters, times and positions in
// decimal; an empty cell is a value not stored.  The comment line carries the
// format version.
const char *const SOMFY_BACKUP_HEADER =
    "# somfy backup v2\n"
    "kind,key,namespace,id,counter,encryption_key,state,physical_remote,open_ms,close_ms,"
    "my_position_bp,repeat_count,venetian,tilt_steps,tilt_inverted,my_tilt_step,nodes\n";

std::string somfy_counter_line(const CounterRow &row) {
  return join_row({row.kind == CounterKind::RTS ? "rts" : "iohc", row.key, row.ns, hex24(row.remote_code),
                   row.has_counter ? std::to_string(row.counter) : ""});
}

std::string somfy_slot_line(const SlotRow &row) {
  char slot_key[12];  // room for any uint8_t index
  snprintf(slot_key, sizeof(slot_key), "%s%02u", SLOT_KEY_PREFIX, static_cast<unsigned>(row.slot));
  std::string key_hex;
  for (uint8_t b : row.encryption_key) {
    char buf[3];
    snprintf(buf, sizeof(buf), "%02X", b);
    key_hex += buf;
  }
  return join_row({"slot", slot_key, MANAGER_NAMESPACE, hex24(row.node_id),
                   row.counter != 0 ? std::to_string(row.counter) : "", key_hex,
                   row.state == SlotState::ACTIVE ? "active" : "archived",
                   row.physical_remote != 0 ? hex24(row.physical_remote) : "", std::to_string(row.open_ms),
                   std::to_string(row.close_ms), std::to_string(row.my_position_bp),
                   std::to_string(row.repeat_count), row.venetian ? "1" : "0",
                   row.venetian ? std::to_string(row.tilt_steps) : "", row.venetian ? (row.tilt_inverted ? "1" : "0") : "",
                   row.venetian ? std::to_string(row.my_tilt_step) : ""});
}

std::string somfy_alias_line(uint8_t index, const AliasRow &row) {
  char alias_key[12];  // room for any uint8_t index
  snprintf(alias_key, sizeof(alias_key), "%s%02u", ALIAS_KEY_PREFIX, static_cast<unsigned>(index));
  std::string nodes;
  for (uint32_t node : row.node_ids) {
    if (!nodes.empty())
      nodes += ' ';
    nodes += hex24(node);
  }
  std::vector<std::string> cells(COLUMN_COUNT);
  cells[COL_KIND] = "alias";
  cells[COL_KEY] = alias_key;
  cells[COL_NAMESPACE] = MANAGER_NAMESPACE;
  cells[COL_ID] = hex24(row.remote_code);
  cells[COL_NODES] = nodes;
  return join_row(cells);
}

bool somfy_backup_parse(const std::string &body, BackupFile &out, std::string &error) {
  out = BackupFile{};
  size_t pos = 0;
  int lineno = 0;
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
      continue;  // the column header row
    // A spreadsheet may pad a row with empty trailing cells, or drop them.
    while (f.size() > COLUMN_COUNT && f.back().empty())
      f.pop_back();
    const std::string where = "line " + std::to_string(lineno) + ": ";
    if (f.size() > COLUMN_COUNT) {
      error = where + "more than " + std::to_string(COLUMN_COUNT) + " columns (" + BACKUP_COLUMNS + ")";
      out = BackupFile{};
      return false;
    }
    f.resize(COLUMN_COUNT);
    const std::string &kind = f[COL_KIND];
    bool ok = false;
    if (kind == "rts" || kind == "iohc") {
      CounterRow r;
      ok = parse_counter_row(f, r);
      if (ok)
        out.counters.push_back(r);
    } else if (kind == "slot") {
      SlotRow r;
      ok = parse_slot_row(f, r);
      if (ok)
        out.slots.push_back(r);
    } else if (kind == "alias") {
      AliasRow r;
      ok = parse_alias_row(f, r);
      if (ok)
        out.aliases.push_back(r);
    } else {
      error = where + "unknown kind '" + kind + "' (rts, iohc, slot or alias)";
      out = BackupFile{};
      return false;
    }
    if (!ok) {
      error = where + "a " + kind + " row with a missing, extra or out-of-range value";
      out = BackupFile{};
      return false;
    }
    const std::string dup = find_duplicate(out);
    if (!dup.empty()) {
      error = where + dup;
      out = BackupFile{};
      return false;
    }
  }
  return true;
}

}  // namespace somfy
}  // namespace esphome
