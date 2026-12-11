// Host-side tests for the v2 CSV backup codec (somfy_record.h).
//
// A restore writes rolling codes and controller identities to flash; a counter
// that goes wrong locks a motor out until it is re-paired. So a malformed or
// half-understood file must be refused whole, and everything the node exports
// must parse back to the same values.
//   c++ -std=c++17 test_somfy_record.cpp ../../components/somfy/somfy_record.cpp

#include "../../components/somfy/somfy_record.h"

#include <cstdio>
#include <cstring>
#include <string>

using namespace esphome::somfy;

namespace {

int g_checks = 0;
int g_passed = 0;

void check(bool ok, const std::string &name) {
  g_checks++;
  if (ok)
    g_passed++;
  std::printf("  %s  %s\n", ok ? "PASS" : "FAIL", name.c_str());
}

/// A key with every byte distinct, so a swapped or dropped byte shows.
constexpr uint8_t SAMPLE_KEY[IOHC_KEY_BYTES] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                                0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
constexpr const char *SAMPLE_KEY_HEX = "00112233445566778899AABBCCDDEEFF";

CounterRow rts_row() {
  CounterRow r;
  r.kind = CounterKind::RTS;
  r.key = "living";
  r.ns = "somfy";
  r.remote_code = 0x123456;
  r.has_counter = true;
  r.counter = 42;
  return r;
}

SlotRow flat_slot() {
  SlotRow s;
  s.slot = 3;
  s.node_id = 0xABCDEF;
  std::memcpy(s.encryption_key, SAMPLE_KEY, sizeof(SAMPLE_KEY));
  s.state = SlotState::ACTIVE;
  s.physical_remote = 0x00A1B2;
  s.open_ms = 21000;
  s.close_ms = 19500;
  s.my_position_bp = 5000;
  s.repeat_count = 4;
  s.counter = 700;
  return s;
}

SlotRow venetian_slot() {
  SlotRow s = flat_slot();
  s.slot = 4;
  s.node_id = 0x000102;
  s.state = SlotState::ARCHIVED;
  s.physical_remote = 0;
  s.venetian = true;
  s.tilt_steps = 12;
  s.tilt_inverted = true;
  s.my_tilt_step = 7;
  return s;
}

bool same(const SlotRow &a, const SlotRow &b) {
  return a.slot == b.slot && a.node_id == b.node_id &&
         std::memcmp(a.encryption_key, b.encryption_key, IOHC_KEY_BYTES) == 0 && a.state == b.state &&
         a.physical_remote == b.physical_remote && a.open_ms == b.open_ms && a.close_ms == b.close_ms &&
         a.my_position_bp == b.my_position_bp && a.repeat_count == b.repeat_count && a.venetian == b.venetian &&
         a.tilt_steps == b.tilt_steps && a.tilt_inverted == b.tilt_inverted && a.my_tilt_step == b.my_tilt_step &&
         a.counter == b.counter;
}

bool parses(const std::string &body, BackupFile &out) {
  std::string error;
  return somfy_backup_parse(body, out, error);
}

/// The file must be refused, and the error must name the offending line.
void refused(const std::string &body, const char *line, const std::string &name) {
  BackupFile out;
  std::string error;
  const bool ok = somfy_backup_parse(body, out, error);
  check(!ok && error.find(line) != std::string::npos && out.counters.empty() && out.slots.empty(),
        name + (ok ? "" : " [" + error + "]"));
}

std::string with_header(const std::string &rows) { return std::string(SOMFY_BACKUP_HEADER) + rows; }

void test_roundtrip() {
  std::printf("-- export parses back unchanged --\n");
  CounterRow iohc = rts_row();
  iohc.kind = CounterKind::IOHC;
  iohc.key = "r00";
  iohc.ns = "somfy_io";
  iohc.has_counter = false;
  AliasRow alias{0x00C0DE, {0xABCDEF, 0x000102}};

  const std::string body = with_header(somfy_counter_line(rts_row()) + somfy_counter_line(iohc) +
                                       somfy_slot_line(flat_slot()) + somfy_slot_line(venetian_slot()) +
                                       somfy_alias_line(5, alias));
  BackupFile f;
  check(parses(body, f), "the exported file parses");
  check(f.counters.size() == 2 && f.slots.size() == 2 && f.aliases.size() == 1, "every row comes back");
  if (f.counters.size() == 2) {
    const CounterRow &r = f.counters[0];
    check(r.kind == CounterKind::RTS && r.key == "living" && r.ns == "somfy" && r.remote_code == 0x123456 &&
              r.has_counter && r.counter == 42,
          "rts row keeps every field");
    check(f.counters[1].kind == CounterKind::IOHC && !f.counters[1].has_counter,
          "an unreadable counter stays unreadable (empty cell)");
  }
  if (f.slots.size() == 2) {
    check(same(f.slots[0], flat_slot()), "flat slot keeps every field");
    check(same(f.slots[1], venetian_slot()), "venetian slot keeps every field");
  }
  if (f.aliases.size() == 1)
    check(f.aliases[0].remote_code == 0x00C0DE && f.aliases[0].node_ids == alias.node_ids,
          "alias keeps its remote and node order");

  check(somfy_slot_line(flat_slot()).find(SAMPLE_KEY_HEX) != std::string::npos, "key is exported as 32 hex digits");
  check(somfy_slot_line(flat_slot()).find(",,,,") != std::string::npos, "a flat slot leaves the tilt cells empty");
  SlotRow no_counter = flat_slot();
  no_counter.counter = 0;
  BackupFile g;
  check(!parses(with_header(somfy_slot_line(no_counter)), g), "an exported slot without a counter is refused");
}

void test_tolerance() {
  std::printf("-- spreadsheet round trips --\n");
  BackupFile f;
  check(parses("", f) && f.counters.empty(), "an empty file has no rows");
  check(parses("# comment\n\n  \nkind,key\nrts,a,somfy,1,1\n", f) && f.counters.size() == 1,
        "comments, blank lines and the header row are skipped");
  check(parses("rts,a,somfy,1,1\r\n", f) && f.counters.size() == 1, "CRLF line ends");
  check(parses("\"rts\",\"a\",\"somfy\",\"0000AB\",\"7\"\n", f) && f.counters.size() == 1 &&
            f.counters[0].remote_code == 0xAB,
        "quoted cells");
  check(parses("rts,a,somfy,1,1,,,,,,,,,,,,,,,\n", f) && f.counters.size() == 1, "padded with empty cells");
  check(parses("rts,a,somfy,1\n", f) && f.counters.size() == 1 && !f.counters[0].has_counter,
        "short row: missing cells are empty");
  check(parses("slot,slot03,somfy_mgr,abcdef,700,00112233445566778899aabbccddeeff,active,,1,1,0,1,0\n", f) &&
            f.slots.size() == 1 && f.slots[0].encryption_key[15] == 0xFF,
        "lower-case hex");
}

void test_refusals() {
  std::printf("-- refused whole, with the line --\n");
  const std::string good = "rts,a,somfy,1,1\n";
  refused(good + "blind,a,somfy,1,1\n", "line 2", "unknown kind");
  refused(good + "rts,a,somfy,1,1,x\n", "line 2", "a cell in a column the kind does not use");
  refused("rts,a,somfy,1,1,,,,,,,,,,,,,x\n", "line 1", "more than 17 columns");
  refused("rts,,somfy,1,1\n", "line 1", "empty key");
  refused("rts,a,namespace_too_long,1,1\n", "line 1", "namespace over 15 characters");
  refused("rts,a,somfy,0,1\n", "line 1", "remote code 0");
  refused("rts,a,somfy,1000000,1\n", "line 1", "remote code over 24 bits");
  refused("rts,a,somfy,1,0\n", "line 1", "counter 0");
  refused("rts,a,somfy,1,65536\n", "line 1", "counter over 16 bits");
  refused("rts,a,somfy,1,-1\n", "line 1", "negative counter");
  refused("rts,a,somfy,1,+5\n", "line 1", "counter with a sign");
  refused(good + good, "line 2", "same namespace and key twice");

  const std::string slot = "slot,slot03,somfy_mgr,ABCDEF,700," + std::string(SAMPLE_KEY_HEX) + ",active,,100,100,0,1,";
  BackupFile f;
  check(parses(slot + "0\n", f), "reference slot row parses");
  refused(slot + "0\n" + slot + "0\n", "line 2", "same slot twice");
  refused("slot,slot32,somfy_mgr,ABCDEF,700," + std::string(SAMPLE_KEY_HEX) + ",active,,100,100,0,1,0\n", "line 1",
          "slot index out of range");
  refused("slot,slot03,somfy,ABCDEF,700," + std::string(SAMPLE_KEY_HEX) + ",active,,100,100,0,1,0\n", "line 1",
          "slot outside the manager namespace");
  refused("slot,slot03,somfy_mgr,ABCDEF,," + std::string(SAMPLE_KEY_HEX) + ",active,,100,100,0,1,0\n", "line 1",
          "slot without a counter");
  refused("slot,slot03,somfy_mgr,ABCDEF,700,0011,active,,100,100,0,1,0\n", "line 1", "short key");
  refused("slot,slot03,somfy_mgr,ABCDEF,700," + std::string(SAMPLE_KEY_HEX) + ",paired,,100,100,0,1,0\n", "line 1",
          "unknown state");
  refused("slot,slot03,somfy_mgr,ABCDEF,700," + std::string(SAMPLE_KEY_HEX) + ",active,,100,100,10001,1,0\n",
          "line 1", "MY position over 100 %");
  refused("slot,slot03,somfy_mgr,ABCDEF,700," + std::string(SAMPLE_KEY_HEX) + ",active,,100,100,0,0,0\n", "line 1",
          "repeat count 0");
  refused(slot + "0,12,0,0\n", "line 1", "tilt cells on a flat slot");
  refused(slot + "1\n", "line 1", "venetian without tilt steps");
  refused(slot + "1,0,0,0\n", "line 1", "tilt steps 0");
  refused(slot + "1,255,0,0\n", "line 1", "tilt steps over 254");
  refused(slot + "1,12,0,13\n", "line 1", "MY tilt beyond the steps");
  refused(slot + "1,12,2,0\n", "line 1", "tilt inverted not 0/1");
  check(parses(slot + "1,12,1,12\n", f) && f.slots.size() == 1 && f.slots[0].my_tilt_step == 12,
        "MY tilt at the last step");
  refused(slot + "0\n" + "slot,slot04,somfy_mgr,ABCDEF,700," + std::string(SAMPLE_KEY_HEX) + ",active,,100,100,0,1,0\n",
          "line 2", "one node id in two slots");

  const std::string alias = "alias,alias00,somfy_mgr,C0DE,,,,,,,,,,,,,";
  check(parses(alias + "ABCDEF 000102\n", f) && f.aliases.size() == 1, "reference alias row parses");
  refused(alias + "\n", "line 1", "alias without nodes");
  refused(alias + "ABCDEF ABCDEF\n", "line 1", "alias naming a node twice");
  refused(alias + "ABCDEF\n" + "alias,alias01,somfy_mgr,C0DE,,,,,,,,,,,,,000102\n", "line 2",
          "two aliases for one remote");
  refused("alias,alias00,somfy_mgr,C0DE,1,,,,,,,,,,,,ABCDEF\n", "line 1", "alias with a counter");
}

}  // namespace

int main() {
  std::printf("Somfy backup codec host tests\n\n");
  test_roundtrip();
  test_tolerance();
  test_refusals();
  std::printf("\n%d/%d checks passed\n", g_passed, g_checks);
  return g_passed == g_checks ? 0 : 1;
}
