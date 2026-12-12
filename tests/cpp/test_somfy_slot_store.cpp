// Host-side tests for the slot store (somfy_slot_store.h) with a fake NVS.
//
// The store decides what reaches flash: the one-time migration of YAML covers
// whose rolling codes are far advanced, every edit on the page, and restores.
// The rules under test are the ones that protect a paired motor: a counter is
// never restarted or moved back, an unreadable record is never overwritten
// automatically, and two slots never share an id, a counter or a label.
//   c++ -std=c++17 test_somfy_slot_store.cpp ../../components/somfy/somfy_slot_store.cpp
//       ../../components/somfy/somfy_record.cpp

#include "../../components/somfy/somfy_slot_store.h"

#include <cstdio>
#include <map>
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

/// NVS stand-in: records and counters in maps, with switchable failures.
class FakeStorage : public SlotStorage {
 public:
  std::map<std::string, std::vector<uint8_t>> records;
  std::map<std::string, uint16_t> counters;  // "ns/key"
  bool fail_writes{false};
  bool fail_counter_reads{false};
  int record_writes{0};

  Read load_record(const std::string &name, std::vector<uint8_t> &blob) override {
    auto it = this->records.find(name);
    if (it == this->records.end())
      return Read::MISSING;
    blob = it->second;
    return Read::FOUND;
  }
  bool save_record(const std::string &name, const std::vector<uint8_t> &blob) override {
    if (this->fail_writes)
      return false;
    this->record_writes++;
    this->records[name] = blob;
    return true;
  }
  bool erase_record(const std::string &name) override {
    if (this->fail_writes)
      return false;
    this->records.erase(name);
    return true;
  }
  Read peek_counter(const std::string &ns, const std::string &key, uint16_t &next) override {
    if (this->fail_counter_reads)
      return Read::FAILED;
    auto it = this->counters.find(ns + "/" + key);
    if (it == this->counters.end())
      return Read::MISSING;
    next = it->second;
    return Read::FOUND;
  }
  bool seed_counter(const std::string &ns, const std::string &key, uint16_t next) override {
    if (this->fail_writes)
      return false;
    this->counters[ns + "/" + key] = next;
    return true;
  }
};

SlotRecord legacy(uint32_t id, const char *label, const char *key) {
  SlotRecord r;
  r.protocol = SlotProtocol::RTS;
  r.remote_id = id;
  r.label = label;
  r.counter_ns = "somfy";
  r.counter_key = key;
  r.open_ms = 40000;
  r.close_ms = 40000;
  r.remotes = {0x111111, 0x999999};
  return r;
}

void test_migration() {
  std::printf("migration\n");
  FakeStorage nvs;
  nvs.counters["somfy/KeyA"] = 1234;
  nvs.counters["somfy/KeyB"] = 4321;
  SlotStore store(nvs, 'r', false, 8);
  store.load();
  const SlotRecord a = legacy(0x0A0001, "Shade A", "KeyA");
  check(store.migrate(0, a) == MigrateOutcome::MIGRATED, "empty slot with an existing counter migrates");
  check(store.state(0) == SlotState::USED && store.record(0).counter_key == "KeyA", "record points at the old key");
  check(nvs.counters["somfy/KeyA"] == 1234, "counter untouched by migration");
  check(store.migrate(0, a) == MigrateOutcome::ALREADY_DONE, "second boot: already migrated");
  const int writes = nvs.record_writes;
  store.migrate(0, a);
  check(nvs.record_writes == writes, "already migrated writes nothing");
  check(store.migrate(0, legacy(0x0A0002, "Shade B", "KeyB")) == MigrateOutcome::SLOT_TAKEN,
        "a different remote never overwrites a used slot");
  check(store.migrate(1, legacy(0x0A0002, "Shade B", "KeyTypo")) == MigrateOutcome::NO_COUNTER &&
            store.state(1) == SlotState::EMPTY,
        "a missing counter key (typo) writes nothing");
  check(store.migrate(1, legacy(0x0A0001, "Shade B", "KeyB")) == MigrateOutcome::INVALID,
        "an id already used by another slot is refused");
  check(store.migrate(1, legacy(0x0A0002, "Shade A", "KeyB")) == MigrateOutcome::INVALID,
        "a label already used is refused");
  SlotRecord bad = legacy(0x0A0002, "Shade B", "KeyB");
  bad.repeat_count = 0;
  check(store.migrate(1, bad) == MigrateOutcome::INVALID, "an invalid entry is refused");
  nvs.fail_counter_reads = true;
  check(store.migrate(1, legacy(0x0A0002, "Shade B", "KeyB")) == MigrateOutcome::STORAGE_ERROR,
        "unreadable NVS writes nothing");
  nvs.fail_counter_reads = false;
  check(store.migrate(1, legacy(0x0A0002, "Shade B", "KeyB")) == MigrateOutcome::MIGRATED, "second shade migrates");

  SlotStore after(nvs, 'r', false, 8);
  after.load();
  check(after.state(0) == SlotState::USED && after.state(1) == SlotState::USED &&
            after.record(1).remotes == legacy(0, "", "").remotes,
        "records survive a reboot");
  check(after.migrate(1, legacy(0x0A0002, "Shade B", "KeyB")) == MigrateOutcome::ALREADY_DONE,
        "migration after reboot is a no-op");
}

void test_broken_records() {
  std::printf("unreadable records\n");
  FakeStorage nvs;
  nvs.counters["somfy/KeyA"] = 10;
  nvs.records["rs02"] = {1, 2, 3};
  SlotStore store(nvs, 'r', false, 4);
  store.load();
  check(store.state(2) == SlotState::BROKEN, "garbage loads as BROKEN");
  check(store.migrate(2, legacy(0x0A0001, "A", "KeyA")) == MigrateOutcome::SLOT_TAKEN &&
            nvs.records["rs02"].size() == 3,
        "migration never overwrites a broken record");
  SlotRecord io = legacy(0x0A0005, "IO", "ic00");
  io.protocol = SlotProtocol::IOHC_1W;
  io.key[0] = 1;
  nvs.records["rs03"] = slot_record_encode(io);
  store.load();
  check(store.state(3) == SlotState::BROKEN, "an io-homecontrol record on the RTS hub is BROKEN");
  check(store.remove(2).empty() && store.state(2) == SlotState::EMPTY && nvs.records.count("rs02") == 0,
        "the user can delete a broken record");
}

void test_edits() {
  std::printf("page edits\n");
  FakeStorage nvs;
  SlotStore store(nvs, 'r', false, 4);
  store.load();
  SlotRecord a = legacy(0x0A0001, "A", "rc00");
  a.counter_ns = SlotStore::NAMESPACE;
  check(store.put(0, a).empty() && nvs.records.count("rs00") == 1, "create stores under rs00");
  check(store.default_counter_key(3) == "rc03" && store.record_name(3) == "rs03", "names per slot");
  SlotRecord b = legacy(0x0A0002, "B", "rc00");
  b.counter_ns = SlotStore::NAMESPACE;
  check(store.put(1, b).find("counter") != std::string::npos, "shared counter refused");
  b.counter_key = "rc01";
  check(store.put(1, b).empty(), "distinct counter accepted");
  SlotRecord io = b;
  io.protocol = SlotProtocol::IOHC_1W;
  io.key[0] = 1;
  check(!store.put(2, io).empty(), "RTS hub refuses io-homecontrol slots");
  check(store.link(0, 0x777777).empty() && store.record(0).remotes.size() == 3, "link a heard remote");
  check(store.unlink(0, 0x777777).empty() && store.record(0).remotes.size() == 2, "unlink it");
  check(!store.link(3, 0x777777).empty(), "link on an empty slot refused");
  nvs.fail_writes = true;
  check(!store.link(0, 0x777777).empty() && store.record(0).remotes.size() == 2,
        "failed write leaves RAM unchanged");
  nvs.fail_writes = false;
  nvs.counters["somfy_slots/rc00"] = 33;
  check(store.remove(0).empty() && nvs.counters["somfy_slots/rc00"] == 33, "delete keeps the counter");
  check(!store.remove(0).empty(), "delete of an empty slot reported");
}

void test_fresh_ids() {
  std::printf("generated ids\n");
  FakeStorage nvs;
  SlotStore store(nvs, 'i', true, 4);
  store.load();
  SlotRecord io = legacy(0x0A0001, "A", "ic00");
  io.protocol = SlotProtocol::IOHC_1W;
  io.key[0] = 1;
  store.put(0, io);
  uint32_t seq[] = {0, IOHC_BROADCAST_ID, 0x0A0001, 0x51A0001, 0x0B0B0B};
  size_t n = 0;
  auto rng = [&]() { return seq[n++ % 5]; };
  check(store.fresh_remote_id(rng) == 0x1A0001, "skips 0, broadcast and taken ids, masks to 24 bits");
  auto stuck = []() { return 0x0A0001u; };
  check(store.fresh_remote_id(stuck) == 0, "a stuck random source gives up");
}

std::string row(const SlotRecord &rec, uint8_t slot, uint16_t counter) {
  BackupSlotRow r;
  r.slot = slot;
  r.counter = counter;
  r.rec = rec;
  return somfy_backup_line(r);
}

bool parse(const std::string &body, BackupFile &file) {
  std::string error;
  return somfy_backup_parse(body, file, error);
}

void test_backup_restore() {
  std::printf("backup and restore\n");
  FakeStorage nvs;
  nvs.counters["somfy/KeyA"] = 1234;
  SlotStore store(nvs, 'r', false, 8);
  store.load();
  store.migrate(0, legacy(0x0A0001, "A", "KeyA"));
  std::string body = somfy_backup_header();
  store.append_backup(body);
  check(body.find("slot,KeyA,somfy,0A0001,1234,rts,0,A,") != std::string::npos, "backup row carries the counter");

  // Restore onto a wiped node: records come back, counters start where they were.
  FakeStorage wiped;
  SlotStore fresh(wiped, 'r', false, 8);
  fresh.load();
  BackupFile file;
  check(parse(body, file) && fresh.check_restore(file).empty(), "own backup passes the check");
  RestoreCounts counts;
  std::string error;
  check(fresh.apply_restore(file, counts, error) && counts.slots == 1 && counts.counters == 1, "restored");
  check(wiped.counters["somfy/KeyA"] == 1234 && fresh.record(0).label == "A", "counter and record back");

  // An old backup restored over a counter that moved on must not move it back.
  wiped.counters["somfy/KeyA"] = 1500;
  counts = {};
  fresh.apply_restore(file, counts, error);
  check(wiped.counters["somfy/KeyA"] == 1500, "restore never lowers a counter");

  // A YAML-era backup (counter rows only) seeds the migrated slot.
  BackupFile old;
  check(parse("rts,KeyA,somfy,0A0001,1600\nrts,KeyZ,somfy,0A0009,5\n", old), "old counter rows parse");
  check(fresh.matches_counter(old, old.counters[0]) && !fresh.matches_counter(old, old.counters[1]),
        "matched by namespace, key and id");
  counts = {};
  check(fresh.check_restore(old).empty() && fresh.apply_restore(old, counts, error) && counts.counters == 1 &&
            wiped.counters["somfy/KeyA"] == 1600,
        "old row raises the counter");
  BackupFile wrong_id;
  parse("rts,KeyA,somfy,0A0002,9000\n", wrong_id);
  check(!fresh.matches_counter(wrong_id, wrong_id.counters[0]), "same key, other id: not matched");

  // Conflicts are found before anything is written.
  BackupFile clash;
  check(parse(row(legacy(0x0A0001, "Other", "KeyQ"), 3, 0), clash), "clash file parses");
  const int writes = wiped.record_writes;
  check(!fresh.check_restore(clash).empty() && wiped.record_writes == writes, "duplicate id refused, no write");
  BackupFile too_far;
  parse(row(legacy(0x0A0003, "Far", "KeyF"), 9, 0), too_far);
  SlotStore small(wiped, 'r', false, 4);
  small.load();
  check(!small.check_restore(too_far).empty(), "slot beyond this hub refused");
  BackupFile replace;
  parse(row(legacy(0x0A0001, "A renamed", "KeyA"), 0, 0), replace);
  check(fresh.check_restore(replace).empty(), "a row may replace its own slot");
}

}  // namespace

int main() {
  test_migration();
  test_broken_records();
  test_edits();
  test_fresh_ids();
  test_backup_restore();
  std::printf("\n%d/%d checks passed\n", g_passed, g_checks);
  return g_passed == g_checks ? 0 : 1;
}
