// Host-side tests for the slot record and the v2 CSV backup codec
// (somfy_record.h).
//
// A record names the rolling-code counter a shade answers to and the remotes
// it follows; a restore writes them to flash. A record that decodes wrongly or
// a half-understood file can lock a motor out until it is re-paired, so every
// export must parse back to the same values and anything malformed is refused.
//   c++ -std=c++17 test_somfy_record.cpp ../../components/somfy/somfy_record.cpp

#include "../../components/somfy/somfy_record.h"

#include <algorithm>
#include <cstdio>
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

SlotRecord rts_record() {
  SlotRecord r;
  r.protocol = SlotProtocol::RTS;
  r.remote_id = 0x0A1B2C;
  r.label = "Patio Window";
  r.counter_ns = "somfy";
  r.counter_key = "KeyExample";
  r.open_ms = 27000;
  r.close_ms = 26000;
  r.repeat_count = 4;
  r.remotes = {0x111111, 0x222222};
  return r;
}

SlotRecord iohc_record() {
  SlotRecord r = rts_record();
  r.protocol = SlotProtocol::IOHC_1W;
  r.label = "Example";
  std::copy(std::begin(SAMPLE_KEY), std::end(SAMPLE_KEY), std::begin(r.key));
  r.has_my_position = true;
  r.my_position_bp = 4200;
  r.venetian = true;
  r.tilt_steps = 10;
  r.tilt_inverted = true;
  r.my_tilt_step = 3;
  return r;
}

bool same(const SlotRecord &a, const SlotRecord &b) {
  return a.protocol == b.protocol && a.remote_id == b.remote_id && a.label == b.label &&
         a.counter_ns == b.counter_ns && a.counter_key == b.counter_key && a.open_ms == b.open_ms &&
         a.close_ms == b.close_ms && a.has_my_position == b.has_my_position &&
         (!a.has_my_position || a.my_position_bp == b.my_position_bp) && a.repeat_count == b.repeat_count &&
         a.venetian == b.venetian && (!a.venetian || (a.tilt_steps == b.tilt_steps &&
                                                      a.tilt_inverted == b.tilt_inverted &&
                                                      a.my_tilt_step == b.my_tilt_step)) &&
         std::equal(std::begin(a.key), std::end(a.key), std::begin(b.key)) && a.target_node == b.target_node &&
         a.remotes == b.remotes && a.cover_type == b.cover_type;
}

bool decodes(const SlotRecord &rec) {
  const std::vector<uint8_t> blob = slot_record_encode(rec);
  SlotRecord back;
  return slot_record_decode(blob.data(), blob.size(), back) && same(rec, back);
}

bool parses(const std::string &body, BackupFile &file) {
  std::string error;
  const bool ok = somfy_backup_parse(body, file, error);
  if (!ok)
    std::printf("        (%s)\n", error.c_str());
  return ok;
}

bool refused(const std::string &body) {
  BackupFile file;
  std::string error;
  return !somfy_backup_parse(body, file, error) && !error.empty() && file.slots.empty() && file.counters.empty();
}

std::string slot_line(const SlotRecord &rec, uint8_t slot = 0, uint16_t counter = 77) {
  BackupSlotRow row;
  row.slot = slot;
  row.counter = counter;
  row.rec = rec;
  return somfy_backup_line(row);
}

void test_record_rules() {
  std::printf("record rules\n");
  check(slot_record_check(rts_record()).empty(), "a plain RTS record is valid");
  check(slot_record_check(iohc_record()).empty(), "a venetian 1W record is valid");
  SlotRecord r = rts_record();
  r.remote_id = 0;
  check(!slot_record_check(r).empty(), "remote id 0 refused");
  r = rts_record();
  r.remote_id = 0x1000000;
  check(!slot_record_check(r).empty(), "a 25-bit remote id refused");
  r = iohc_record();
  r.remote_id = IOHC_BROADCAST_ID;
  check(!slot_record_check(r).empty(), "the io-homecontrol broadcast id refused");
  r = rts_record();
  r.label = "";
  check(!slot_record_check(r).empty(), "empty label refused");
  r.label = "A,B";
  check(!slot_record_check(r).empty(), "label with a comma refused (CSV)");
  r.label = "Quote\"d";
  check(!slot_record_check(r).empty(), "label with a quote refused");
  r.label = std::string(SLOT_LABEL_MAX + 1, 'x');
  check(!slot_record_check(r).empty(), "label over the limit refused");
  r.label = "K\xC3\xBC" "che";
  check(slot_record_check(r).empty(), "UTF-8 label accepted");
  r = rts_record();
  r.counter_key = "this key is too long";
  check(!slot_record_check(r).empty(), "counter key over 15 chars refused");
  r.counter_key = "has space";
  check(!slot_record_check(r).empty(), "counter key with a space refused");
  r = rts_record();
  r.open_ms = 999;
  check(!slot_record_check(r).empty(), "travel under 1 s refused");
  r = rts_record();
  r.repeat_count = REPEAT_COUNT_MAX + 1;
  check(!slot_record_check(r).empty(), "repeat count over the cap refused");
  r = rts_record();
  r.venetian = true;
  check(!slot_record_check(r).empty(), "tilt on RTS refused");
  r = rts_record();
  r.key[3] = 1;
  check(!slot_record_check(r).empty(), "a key on RTS refused");
  r = iohc_record();
  std::fill(std::begin(r.key), std::end(r.key), 0);
  check(!slot_record_check(r).empty(), "1W without a key refused");
  r = iohc_record();
  r.protocol = SlotProtocol::IOHC_2W;
  check(!slot_record_check(r).empty(), "2W without a target node refused");
  r.target_node = 0x0C0FFE;
  check(slot_record_check(r).empty(), "2W with a target node accepted");
  r = rts_record();
  r.remotes = {0x222222, 0x111111};
  check(!slot_record_check(r).empty(), "unsorted remotes refused");
  r.remotes = {r.remote_id};
  check(!slot_record_check(r).empty(), "own id as a followed remote refused");
}

void test_remotes() {
  std::printf("link and unlink\n");
  SlotRecord r = rts_record();
  check(slot_add_remote(r, 0x150000).empty() && r.remotes[1] == 0x150000, "inserted in order");
  check(!slot_add_remote(r, 0x150000).empty(), "duplicate refused");
  check(!slot_add_remote(r, r.remote_id).empty(), "own id refused");
  for (uint32_t id = 0x300000; r.remotes.size() < SLOT_MAX_REMOTES; id++)
    slot_add_remote(r, id);
  check(!slot_add_remote(r, 0x400000).empty(), "ninth remote refused");
  check(slot_remove_remote(r, 0x150000).empty() && r.remotes.size() == SLOT_MAX_REMOTES - 1, "removed");
  check(!slot_remove_remote(r, 0x150000).empty(), "removing a missing remote reports it");
  r.remotes.clear();
  check(slot_record_check(r).empty(), "no remotes is valid (follows none)");
}

void test_blob() {
  std::printf("NVS blob\n");
  check(decodes(rts_record()), "RTS record round-trips");
  check(decodes(iohc_record()), "venetian 1W record round-trips");
  SlotRecord two = iohc_record();
  two.protocol = SlotProtocol::IOHC_2W;
  two.target_node = 0xABCDEF;
  check(decodes(two), "2W record round-trips");
  std::vector<uint8_t> blob = slot_record_encode(rts_record());
  SlotRecord out;
  std::vector<uint8_t> bad = blob;
  bad[10] ^= 0x01;
  check(!slot_record_decode(bad.data(), bad.size(), out), "flipped bit fails the checksum");
  check(!slot_record_decode(blob.data(), blob.size() - 1, out), "truncated blob refused");
  bad = blob;
  bad[0] = 'X';
  check(!slot_record_decode(bad.data(), bad.size(), out), "wrong magic refused");
  bad = blob;
  bad[4] = 3;
  check(!slot_record_decode(bad.data(), bad.size(), out), "unknown version refused");
  check(!slot_record_decode(nullptr, 0, out), "null refused");
}

/// FNV-1a, as the blob checksum, to build a version 1 blob by hand.
uint32_t fnv1a(const std::vector<uint8_t> &data) {
  uint32_t hash = 2166136261u;
  for (uint8_t b : data) {
    hash ^= b;
    hash *= 16777619u;
  }
  return hash;
}

void test_cover_type() {
  std::printf("cover type\n");
  CoverType t = CoverType::GATE;
  check(slot_cover_type_parse("", t) && t == CoverType::SHUTTER, "empty is a shutter");
  check(slot_cover_type_parse("garage", t) && t == CoverType::GARAGE, "garage parses");
  check(!slot_cover_type_parse("Garage", t), "names are lower case");
  bool names_round_trip = true;
  for (uint8_t i = 0; i < COVER_TYPE_COUNT; i++) {
    const auto type = static_cast<CoverType>(i);
    names_round_trip = names_round_trip && slot_cover_type_parse(slot_cover_type_name(type), t) && t == type;
  }
  check(names_round_trip, "every type's name parses back to it");

  SlotRecord garage = rts_record();
  garage.cover_type = CoverType::GARAGE;
  check(decodes(garage), "garage record round-trips");
  SlotRecord bad = garage;
  bad.cover_type = static_cast<CoverType>(COVER_TYPE_COUNT);
  check(!slot_record_check(bad).empty(), "out-of-range type refused");

  // A version 1 blob (written before the field): version byte 1, no type byte.
  std::vector<uint8_t> v1 = slot_record_encode(rts_record());
  v1.resize(v1.size() - 5);  // checksum and the type byte
  v1[4] = 1;
  const uint32_t sum = fnv1a(v1);
  for (int i = 0; i < 4; i++)
    v1.push_back(static_cast<uint8_t>(sum >> (8 * i)));
  SlotRecord out;
  out.cover_type = CoverType::GATE;
  check(slot_record_decode(v1.data(), v1.size(), out) && same(out, rts_record()), "version 1 blob reads as a shutter");

  const std::string shutter_line = somfy_backup_line({0, 0, rts_record()});
  check(shutter_line.back() == '\n' && shutter_line[shutter_line.size() - 2] == ',',
        "a shutter writes an empty type cell (older firmware restores it)");
  BackupFile file;
  check(parses(somfy_backup_header() + somfy_backup_line({1, 0, garage}), file) && file.slots.size() == 1 &&
            same(file.slots[0].rec, garage),
        "garage backup row round-trips");
  std::string old_row = somfy_backup_line({1, 0, rts_record()});
  old_row.erase(old_row.size() - 2, 1);  // the 19-column row of older firmware
  check(parses(somfy_backup_header() + old_row, file) && file.slots[0].rec.cover_type == CoverType::SHUTTER,
        "a row without the type column restores as a shutter");
  std::string typo = somfy_backup_line({1, 0, rts_record()});
  typo.insert(typo.size() - 1, "barn");
  check(refused(somfy_backup_header() + typo), "unknown type in a backup refused");
}

void test_hex() {
  std::printf("hex fields\n");
  uint32_t v = 0;
  check(slot_parse_hex24("0x012345", v) && v == 0x012345, "0x prefix accepted");
  check(slot_parse_hex24("a1b2c3", v) && v == 0xA1B2C3, "lower case accepted");
  check(!slot_parse_hex24("1000000", v), "seven digits refused");
  check(!slot_parse_hex24("000000", v), "zero refused");
  check(!slot_parse_hex24("12 34", v) && !slot_parse_hex24("-1", v) && !slot_parse_hex24("", v), "junk refused");
  check(slot_hex24(0x12345) == "012345", "ids written with six digits");
  uint8_t key[IOHC_KEY_BYTES];
  check(slot_parse_key(SAMPLE_KEY_HEX, key) && slot_key_hex(key) == SAMPLE_KEY_HEX, "key round-trips");
  check(!slot_parse_key("00112233445566778899AABBCCDDEEF", key), "31 digits refused");
  check(!slot_parse_key("00112233445566778899AABBCCDDEEFG", key), "non-hex refused");
}

void test_backup_round_trip() {
  std::printf("backup round trip\n");
  SlotRecord two = iohc_record();
  two.protocol = SlotProtocol::IOHC_2W;
  two.target_node = 0x0C0FFE;
  two.label = "Two";
  two.remote_id = 0x0D0D0D;
  two.counter_key = "ic01";
  const std::string body = somfy_backup_header() + slot_line(rts_record(), 3, 1234) + slot_line(iohc_record(), 0) +
                           slot_line(two, 1, 0);
  BackupFile file;
  check(parses(body, file) && file.slots.size() == 3, "three slots parse");
  check(file.slots[0].slot == 3 && file.slots[0].counter == 1234 && same(file.slots[0].rec, rts_record()),
        "RTS slot back identical");
  check(same(file.slots[1].rec, iohc_record()), "1W slot back identical, key included");
  check(file.slots[2].counter == 0 && same(file.slots[2].rec, two), "2W slot back, empty counter is 0");
  check(body.find("# somfy backup v2\n") == 0, "header keeps the v2 label");
}

void test_legacy_rows() {
  std::printf("rows from the YAML-cover era\n");
  BackupFile file;
  const std::string old =
      "# somfy backup v2\n"
      "kind,key,namespace,id,counter,encryption_key,state,physical_remote,open_ms,close_ms,"
      "my_position_bp,repeat_count,venetian,tilt_steps,tilt_inverted,my_tilt_step,nodes\n"
      "rts,KeyExample,somfy,0A1B2C,1234,,,,,,,,,,,,\r\n"
      "iohc,KeyOther,somfy,0D0E0F,12\n";
  check(parses(old, file) && file.counters.size() == 2, "old rts and iohc counter rows parse");
  check(!file.counters[0].iohc && file.counters[0].ns == "somfy" && file.counters[0].key == "KeyExample" &&
            file.counters[0].remote_id == 0x0A1B2C && file.counters[0].counter == 1234,
        "counter row values");
  check(file.counters[1].iohc, "iohc row flagged");
  check(refused("rts,KeyExample,somfy,0A1B2C,1234,x\n"), "counter row with extra cell refused");
  check(refused("slot,slot00,somfy_mgr,0A1B2C,5," + std::string(SAMPLE_KEY_HEX) + ",active,,30000,30000,5000,4,0\n"),
        "old manager slot row refused");
  check(refused("alias,alias00,somfy_mgr,0A1B2C,,,,,,,,,,,,,0D0E0F\n"), "old alias row refused");
}

void test_refusals() {
  std::printf("refusals\n");
  const std::string good = slot_line(rts_record());
  BackupFile file;
  check(parses(good, file), "baseline parses");
  check(refused(good + slot_line(rts_record())), "same slot twice refused");
  std::string s = good;
  s.replace(s.find(",rts,"), 5, ",zz,");
  check(refused(s), "unknown protocol refused");
  check(refused("bogus,a,b\n"), "unknown kind refused");
  check(refused(good + "slot,KeyExample,somfy,0A1B2C,0,rts,1,X,,,30000,30000,,4,0,,,,\n"), "counter 0 refused");
  check(refused("slot,KeyExample,somfy,0A1B2C,5,rts,1,X,,,30000,30000,,4,0,3,,,\n"), "tilt cell on non-venetian");
  check(refused("slot,KeyExample,somfy,0A1B2C,5,rts,1,X,,,30000,30000,,4,0,,,,111111 111111\n"),
        "duplicate remote refused");
  check(refused("slot,KeyExample,somfy,0A1B2C,5,1w,1,X,,,30000,30000,,4,0,,,,\n"), "1W without key refused");
  check(refused("slot,KeyExample,somfy,0A1B2C,5,rts,40,X,,,30000,30000,,4,0,,,,\n"), "slot index out of range");
  check(refused(good + good.substr(0, good.size() - 1) + ",,,x\n"), "too many columns refused");
  BackupFile padded;
  check(parses("\"slot\",KeyExample,somfy,0A1B2C,5,rts,1,X,,,30000,30000,,4,0,,,,,,,\n", padded) &&
            padded.slots.size() == 1,
        "quoted kind and trailing empty cells tolerated");
}

}  // namespace

int main() {
  test_record_rules();
  test_remotes();
  test_blob();
  test_cover_type();
  test_hex();
  test_backup_round_trip();
  test_legacy_rows();
  test_refusals();
  std::printf("\n%d/%d checks passed\n", g_passed, g_checks);
  return g_passed == g_checks ? 0 : 1;
}
