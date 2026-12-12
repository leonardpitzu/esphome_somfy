// Host-side end-to-end tests for the RTS slot bank (somfy_slots.cpp).
//
// The bank is the piece that turns NVS records into live covers: it runs the
// one-time migration of the YAML covers, registers the entities, and serves
// the page actions.  A mistake there loses a shade's rolling code or binds a
// cover to the wrong remote, and no compile catches it.  These tests run the
// REAL bank, slot store, record codec, RTS cover, hub and NVS rolling code
// storage against an in-memory NVS, so the counters the covers advance are
// the same keys the bank reads and writes.

#include "../../components/somfy/somfy_slots.h"

#include "esphome/components/logger/logger.h"
#include "esphome/components/remote_transmitter/remote_transmitter.h"
#include "esphome/core/application.h"
#include "esphome/core/helpers.h"

#include <esp_random.h>
#include <nvs.h>
#include <nvs_flash.h>

#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Stub runtime
// ---------------------------------------------------------------------------

namespace esphome {

static uint32_t g_millis = 0;
uint32_t millis() { return g_millis; }

Application App;  // NOLINT

namespace logger {
static Logger g_logger;
Logger *global_logger = &g_logger;
}  // namespace logger

}  // namespace esphome

// In-memory NVS.  A namespace exists once opened READWRITE, as on the chip
// (READONLY on a missing one is ESP_ERR_NVS_NOT_FOUND).
namespace {

struct FakeNvs {
  std::set<std::string> namespaces;
  std::map<std::string, uint16_t> u16;                // "ns/key"
  std::map<std::string, std::vector<uint8_t>> blobs;  // "ns/key"
  std::map<nvs_handle_t, std::string> handles;
  nvs_handle_t next_handle{1};
  uint32_t random_value{0x00C0FFEE};

  void reset() { *this = FakeNvs{}; }
  std::string path(nvs_handle_t handle, const char *key) const { return this->handles.at(handle) + "/" + key; }
};

FakeNvs g_nvs;

}  // namespace

esp_err_t nvs_flash_init() { return ESP_OK; }
const char *esp_err_to_name(esp_err_t err) { return err == ESP_OK ? "ESP_OK" : "ESP_ERR"; }

esp_err_t nvs_open(const char *name, nvs_open_mode_t mode, nvs_handle_t *out) {
  if (mode == NVS_READWRITE) {
    g_nvs.namespaces.insert(name);
  } else if (g_nvs.namespaces.count(name) == 0) {
    return ESP_ERR_NVS_NOT_FOUND;
  }
  *out = g_nvs.next_handle++;
  g_nvs.handles[*out] = name;
  return ESP_OK;
}

void nvs_close(nvs_handle_t handle) { g_nvs.handles.erase(handle); }

esp_err_t nvs_get_u16(nvs_handle_t handle, const char *key, uint16_t *out) {
  auto it = g_nvs.u16.find(g_nvs.path(handle, key));
  if (it == g_nvs.u16.end())
    return ESP_ERR_NVS_NOT_FOUND;
  *out = it->second;
  return ESP_OK;
}

esp_err_t nvs_set_u16(nvs_handle_t handle, const char *key, uint16_t value) {
  g_nvs.u16[g_nvs.path(handle, key)] = value;
  return ESP_OK;
}

esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out, size_t *length) {
  auto it = g_nvs.blobs.find(g_nvs.path(handle, key));
  if (it == g_nvs.blobs.end())
    return ESP_ERR_NVS_NOT_FOUND;
  if (out != nullptr) {
    if (*length < it->second.size())
      return ESP_FAIL;
    std::memcpy(out, it->second.data(), it->second.size());
  }
  *length = it->second.size();
  return ESP_OK;
}

esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *value, size_t length) {
  const auto *bytes = static_cast<const uint8_t *>(value);
  g_nvs.blobs[g_nvs.path(handle, key)] = std::vector<uint8_t>(bytes, bytes + length);
  return ESP_OK;
}

esp_err_t nvs_erase_key(nvs_handle_t handle, const char *key) {
  const std::string path = g_nvs.path(handle, key);
  if (g_nvs.u16.erase(path) + g_nvs.blobs.erase(path) == 0)
    return ESP_ERR_NVS_NOT_FOUND;
  return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t handle) {
  (void) handle;
  return ESP_OK;
}

uint32_t esp_random() { return g_nvs.random_value; }
void esp_fill_random(void *buf, size_t len) { std::memset(buf, 0x5A, len); }

// ---------------------------------------------------------------------------
// Assertions
// ---------------------------------------------------------------------------

static int g_checks = 0;
static int g_passed = 0;

static void check(bool ok, const char *name) {
  g_checks++;
  if (ok) {
    g_passed++;
    printf("  PASS  %s\n", name);
  } else {
    printf("  FAIL  %s\n", name);
  }
}

// ---------------------------------------------------------------------------
// Fixture
// ---------------------------------------------------------------------------

using namespace esphome;
using somfy::SlotState;

namespace {

constexpr uint32_t COVER_CODE = 0x123456;     // the virtual remote paired to the motor
constexpr uint32_t WALL_REMOTE = 0xABCDEF;    // a physical remote the cover follows
constexpr uint32_t STRANGER = 0x111111;       // a remote nobody linked
constexpr uint16_t LIVE_COUNTER = 1000;       // a counter far from its initial value
constexpr uint32_t TRAVEL_MS = 10000;
constexpr uint8_t SHUTTER_DC = 3;             // device class index from codegen
constexpr uint8_t SLOT_COUNT = 4;
const char *const LABEL = "Rex Window";

/// Exposes the hub's RX fan-out, as if a frame had been decoded off the air.
class TestHub : public somfy::SomfyRtsHub {
 public:
  void deliver(uint32_t remote_code, somfy::RtsCommand command) {
    somfy::RtsDecodedFrame frame{};
    frame.remote_code = remote_code;
    frame.command = command;
    frame.rolling_code = 0x42;
    for (auto &cb : this->rx_callbacks_)
      cb(frame);
  }
};

/// Exposes the covers the bank built.
class TestBank : public somfy::SomfyRtsSlots {
 public:
  cover::Cover *cover(uint8_t i) { return this->cover_(i); }
};

uint16_t counter(const std::string &ns, const std::string &key) {
  auto it = g_nvs.u16.find(ns + "/" + key);
  return it == g_nvs.u16.end() ? 0 : it->second;
}

using Params = std::map<std::string, std::string>;

somfy::SlotParam params(const Params &p) {
  return [p](const char *name, std::string &value) {
    auto it = p.find(name);
    if (it == p.end())
      return false;
    value = it->second;
    return true;
  };
}

/// One boot of the node: hub, transmitter and bank, with an optional migration.
struct Boot {
  remote_transmitter::RemoteTransmitterComponent tx;
  TestHub hub;
  TestBank bank;

  explicit Boot(bool with_migration) {
    App.covers.clear();
    this->hub.set_remote_transmitter(&this->tx);
    this->hub.setup();
    this->bank.set_hub(&this->hub);
    this->bank.set_slot_count(SLOT_COUNT);
    this->bank.set_device_class_index(SHUTTER_DC);
    if (with_migration) {
      this->bank.add_migration(0, LABEL, COVER_CODE, "somfy", "KeyA", TRAVEL_MS, TRAVEL_MS, 4, {WALL_REMOTE});
      // A typo in the key: the counter does not exist, nothing may be written.
      this->bank.add_migration(1, "Rex Door", 0x123457, "somfy", "KeyTypo", TRAVEL_MS, TRAVEL_MS, 4, {});
    }
    this->bank.create_slots();
    this->bank.setup();
  }

  std::string act(const char *action, uint8_t slot, const Params &p = {}) {
    return this->bank.handle(action, slot, params(p));
  }

  void advance(uint32_t ms) {
    for (uint32_t elapsed = 0; elapsed < ms; elapsed += 20) {
      g_millis += 20;
      this->bank.loop();
    }
  }

  std::string json() {
    std::string out;
    this->bank.append_json(out);
    return out;
  }
};

bool contains(const std::string &haystack, const std::string &needle) {
  return haystack.find(needle) != std::string::npos;
}

void fresh_nvs() {
  g_nvs.reset();
  g_millis = 1000;
  // The YAML cover's counter as the old firmware left it.
  g_nvs.namespaces.insert("somfy");
  g_nvs.u16["somfy/KeyA"] = LIVE_COUNTER;
}

}  // namespace

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

/// The YAML cover moves into slot 0 on its existing counter, under its name.
static void test_migration() {
  printf("migration\n");
  fresh_nvs();
  Boot boot(true);

  check(boot.bank.store().state(0) == SlotState::USED, "migrated slot is used");
  const auto &rec = boot.bank.store().record(0);
  check(rec.remote_id == COVER_CODE && rec.counter_ns == "somfy" && rec.counter_key == "KeyA",
        "record points at the old remote and counter");
  check(rec.remotes.size() == 1 && rec.remotes[0] == WALL_REMOTE, "allowed remote carried over");
  check(counter("somfy", "KeyA") == LIVE_COUNTER, "migration leaves the counter alone");
  check(g_nvs.blobs.count("somfy_slots/rs00") == 1, "record written to NVS");

  check(boot.bank.store().state(1) == SlotState::EMPTY, "missing counter: slot stays empty");
  check(g_nvs.u16.count("somfy/KeyTypo") == 0, "missing counter is not created");

  check(App.covers.size() == 1, "only the used slot is registered");
  if (!App.covers.empty()) {
    const auto &reg = App.covers[0];
    check(std::strcmp(reg.name, LABEL) == 0, "entity name is the old cover name");
    check(reg.hash == fnv1_hash_object_id(LABEL, std::strlen(LABEL)), "object id hash matches a YAML cover");
    check(reg.fields == SHUTTER_DC, "device class carried in the entity fields");
    check(reg.obj == boot.bank.cover(0), "registered object is the slot's cover");
  }

  const std::string json = boot.json();
  check(contains(json, "slot 0 Rex Window: migrated"), "page reports the migration");
  check(contains(json, "slot 1 Rex Door: counter key not found"), "page reports the missing counter");
  check(contains(json, "\"counter\":1000"), "page shows the live counter");
}

/// A second boot with the migrate: block still in the YAML changes nothing.
static void test_migration_is_idempotent() {
  printf("migration on the next boot\n");
  fresh_nvs();
  { Boot first(true); }
  const auto blob = g_nvs.blobs["somfy_slots/rs00"];
  Boot second(true);
  check(contains(second.json(), "slot 0 Rex Window: already migrated"), "second run reports already done");
  check(g_nvs.blobs["somfy_slots/rs00"] == blob, "record unchanged");
  check(counter("somfy", "KeyA") == LIVE_COUNTER, "counter unchanged");
  check(App.covers.size() == 1, "still registered");
}

/// After the migrate: block is removed, the slot comes back from NVS alone.
static void test_boot_without_migration() {
  printf("boot without migrate:\n");
  fresh_nvs();
  { Boot first(true); }
  Boot plain(false);
  check(plain.bank.store().state(0) == SlotState::USED, "slot loaded from NVS");
  check(App.covers.size() == 1 && std::strcmp(App.covers[0].name, LABEL) == 0, "registered under its label");
  check(!contains(plain.json(), "migrated"), "no migration report");
}

/// Commands from HA and the page send on the slot's own counter only.
static void test_tx_uses_the_slot_counter() {
  printf("TX\n");
  fresh_nvs();
  Boot boot(true);

  check(boot.act("open", 0).empty(), "open accepted");
  check(boot.tx.transmit_count == 1, "one frame sent");
  check(counter("somfy", "KeyA") == LIVE_COUNTER + 1, "counter advanced by one");
  boot.advance(TRAVEL_MS + 200);
  check(boot.bank.cover(0)->position == 1.0f, "cover reaches open");

  boot.bank.cover(0)->make_call().set_command_close().perform();
  check(counter("somfy", "KeyA") == LIVE_COUNTER + 2, "HA close advances the same counter");
  check(boot.act("open", 1) == "slot is not in use", "empty slot refuses commands");
  check(boot.tx.transmit_count == 2, "nothing sent for the empty slot");
}

/// A linked physical remote moves the cover; anything else is only listed.
static void test_rx_and_heard_list() {
  printf("RX\n");
  fresh_nvs();
  Boot boot(true);
  boot.bank.cover(0)->position = 1.0f;

  boot.hub.deliver(STRANGER, somfy::RtsCommand::Down);
  boot.advance(1000);
  check(boot.bank.cover(0)->position == 1.0f, "unlinked remote does not move the cover");

  boot.hub.deliver(WALL_REMOTE, somfy::RtsCommand::Down);
  boot.advance(1000);
  check(boot.bank.cover(0)->position < 1.0f, "linked remote moves the cover");

  boot.hub.deliver(COVER_CODE, somfy::RtsCommand::Up);
  const std::string json = boot.json();
  check(contains(json, "\"id\":\"111111\",\"command\":\"DOWN\""), "stranger listed as heard");
  check(contains(json, "\"id\":\"ABCDEF\""), "wall remote listed as heard");
  check(!contains(json, "\"heard\":[{\"id\":\"123456\""), "own remote id is not listed");
  check(counter("somfy", "KeyA") == LIVE_COUNTER, "RX never touches the counter");
}

/// Page life cycle of a new virtual remote: create, pair, link, edit, delete.
static void test_page_actions() {
  printf("page actions\n");
  fresh_nvs();
  Boot boot(true);

  check(boot.act("create", 0) == "slot is not empty", "create refuses a used slot");
  check(boot.act("create", 2, {{"label", "Rex Shed"}, {"open_ms", "500"}}) == "open time out of range",
        "create validates the times");
  check(boot.bank.store().state(2) == SlotState::EMPTY, "refused create writes nothing");
  check(!boot.bank.reboot_needed(), "no reboot needed yet");

  check(boot.act("create", 2, {{"label", "Rex Shed"}, {"open_ms", "20000"}, {"close_ms", "18000"}}).empty(),
        "create with a generated id");
  const auto &rec = boot.bank.store().record(2);
  check(rec.remote_id == (g_nvs.random_value & somfy::REMOTE_ID_MAX), "id comes from the RNG");
  check(rec.counter_ns == "somfy_slots" && rec.counter_key == "rc02", "own counter key");
  check(rec.remotes.empty(), "a new slot follows no remote");
  check(boot.bank.reboot_needed(), "new entity needs a reboot");

  check(boot.act("prog", 2).empty(), "PROG accepted");
  check(boot.tx.transmit_count == 1, "PROG sent");
  check(counter("somfy_slots", "rc02") == 2, "PROG used the new counter from 1");
  check(counter("somfy", "KeyA") == LIVE_COUNTER, "other slot's counter untouched");

  check(boot.act("link", 2, {{"remote", "zz"}}) == "remote must be a hex id", "link validates the id");
  check(boot.act("link", 2, {{"remote", "111111"}}).empty(), "link a heard remote");
  boot.bank.cover(2)->position = 1.0f;
  boot.hub.deliver(STRANGER, somfy::RtsCommand::Down);
  boot.advance(1000);
  check(boot.bank.cover(2)->position < 1.0f, "linked remote now moves the new cover");

  check(boot.act("unlink", 2, {{"remote", "111111"}}).empty(), "unlink");
  boot.advance(TRAVEL_MS * 3);
  const float rest = boot.bank.cover(2)->position;
  boot.hub.deliver(STRANGER, somfy::RtsCommand::Up);
  boot.advance(1000);
  check(boot.bank.cover(2)->position == rest, "unlinked remote no longer moves it");

  check(boot.act("update", 2, {{"counter", "500"}}).empty(), "hand resync of the counter");
  check(counter("somfy_slots", "rc02") == 500, "counter seeded");
  check(boot.act("update", 2, {{"counter", "0"}}) == "counter must be 1..65535", "counter 0 refused");
  check(counter("somfy_slots", "rc02") == 500, "refused update leaves the counter");

  check(boot.act("delete", 2).empty(), "delete");
  check(boot.bank.store().state(2) == SlotState::EMPTY, "slot empty after delete");
  check(counter("somfy_slots", "rc02") == 500, "delete keeps the counter (never reuse a code)");
  check(boot.act("open", 2) == "slot is not in use", "deleted slot refuses commands");
}

/// Renaming a registered slot needs a reboot; times apply at once.
static void test_update_migrated_slot() {
  printf("update\n");
  fresh_nvs();
  Boot boot(true);
  check(boot.act("update", 0, {{"open_ms", "15000"}}).empty(), "times accepted");
  check(!boot.bank.reboot_needed(), "times need no reboot");
  check(boot.bank.store().record(0).open_ms == 15000, "times stored");
  check(boot.act("update", 0, {{"label", "Rex Bay"}}).empty(), "rename accepted");
  check(boot.bank.reboot_needed(), "rename needs a reboot");
  check(counter("somfy", "KeyA") == LIVE_COUNTER, "update leaves the counter");
}

/// An unreadable record is shown as broken, never registered, and deletable.
static void test_broken_record() {
  printf("broken record\n");
  fresh_nvs();
  g_nvs.namespaces.insert("somfy_slots");
  g_nvs.blobs["somfy_slots/rs03"] = {0x00, 0x01, 0x02};
  Boot boot(false);
  check(boot.bank.store().state(3) == SlotState::BROKEN, "garbage record is broken");
  check(App.covers.empty(), "broken slot not registered");
  check(boot.act("open", 3) == "slot is not in use", "broken slot refuses commands");
  check(boot.act("delete", 3).empty(), "broken slot can be deleted");
  check(g_nvs.blobs.count("somfy_slots/rs03") == 0, "record erased");
}

int main() {
  test_migration();
  test_migration_is_idempotent();
  test_boot_without_migration();
  test_tx_uses_the_slot_counter();
  test_rx_and_heard_list();
  test_page_actions();
  test_update_migrated_slot();
  test_broken_record();
  printf("%d/%d checks passed\n", g_passed, g_checks);
  return g_passed == g_checks ? 0 : 1;
}
