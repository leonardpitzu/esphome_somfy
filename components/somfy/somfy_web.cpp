// Routes of the somfy web page (see somfy_web.h).

#include "somfy_web.h"

#ifdef USE_SOMFY_SLOTS

#include "esphome/core/application.h"
#include "esphome/core/log.h"

#include <cinttypes>
#include <cstdlib>
#include <memory>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "somfy_loop_call.h"
#include "somfy_record.h"

namespace esphome {
namespace somfy {

static const char *const TAG = "somfy.web";
/// How long a web request waits for the main loop to take its job.
static constexpr uint32_t LOOP_CALL_TIMEOUT_MS = 2000;
/// Delay before a requested reboot, so the reply leaves first.
static constexpr uint32_t REBOOT_DELAY_MS = 500;

/// Every field a slot action may carry; anything else in the query is ignored.
static const char *const SLOT_PARAMS[] = {
    "bank",     "slot",    "action",         "label",       "remote_id",  "counter",       "open_ms",
    "close_ms", "repeat",  "my_bp",          "venetian",    "tilt_steps", "tilt_inverted", "my_tilt_step",
    "remote",   "protocol", "encryption_key", "target_node", "cover_type",
};

void SomfyWeb::setup() {
  if (this->web_server_base_ != nullptr)
    this->web_server_base_->add_handler(new SomfyWebHandler(this));  // NOLINT: owned by the web server
}

void SomfyWeb::dump_config() {
  ESP_LOGCONFIG(TAG, "Somfy web page: %u slot banks", static_cast<unsigned>(this->banks_.size()));
}

// ===========================================================================
// Jobs (main loop)
// ===========================================================================

SomfySlotBank *SomfyWeb::bank_(const std::string &name) {
  for (SomfySlotBank *bank : this->banks_) {
    if (name == bank->name())
      return bank;
  }
  return nullptr;
}

SomfyWeb::Result SomfyWeb::slots_json() {
  Result r;
  bool reboot = false;
  r.body = "{\"banks\":[";
  for (size_t b = 0; b < this->banks_.size(); b++) {
    if (b > 0)
      r.body += ',';
    this->banks_[b]->append_json(r.body);
    reboot = reboot || this->banks_[b]->reboot_needed();
  }
  r.body += "],\"reboot_needed\":";
  r.body += reboot ? "true" : "false";
  r.body += '}';
  return r;
}

SomfyWeb::Result SomfyWeb::slot_action(const std::vector<std::pair<std::string, std::string>> &params) {
  auto param = [&params](const char *name, std::string &value) {
    for (const auto &p : params) {
      if (p.first == name) {
        value = p.second;
        return true;
      }
    }
    return false;
  };
  std::string bank_name, slot_text, action;
  if (!param("bank", bank_name) || !param("slot", slot_text) || !param("action", action))
    return {400, "bank, slot and action are required"};
  SomfySlotBank *bank = this->bank_(bank_name);
  if (bank == nullptr)
    return {400, "no such bank"};
  char *end = nullptr;
  const unsigned long slot = strtoul(slot_text.c_str(), &end, 10);
  if (slot_text.empty() || *end != '\0' || slot > SLOTS_MAX)
    return {400, "bad slot"};
  const std::string why = bank->handle(action, static_cast<uint8_t>(slot), param);
  if (!why.empty()) {
    ESP_LOGW(TAG, "%s slot %lu %s refused: %s", bank_name.c_str(), slot, action.c_str(), why.c_str());
    return {422, why};
  }
  return {200, "ok"};
}

SomfyWeb::Result SomfyWeb::reboot() {
  ESP_LOGI(TAG, "Reboot requested from the page");
  this->set_timeout(REBOOT_DELAY_MS, []() { App.safe_reboot(); });
  return {200, "rebooting"};
}

SomfyWeb::Result SomfyWeb::build_backup(std::string &body) {
  body = somfy_backup_header();
  for (SomfySlotBank *bank : this->banks_)
    bank->append_backup(body);
  return {200, ""};
}

SomfyWeb::Result SomfyWeb::apply_backup(const std::string &body) {
  BackupFile file;
  std::string error;
  if (!somfy_backup_parse(body, file, error))
    return {422, "nothing restored: " + error};

  // Pass 1: every bank checks the whole file; nothing is written yet.
  for (SomfySlotBank *bank : this->banks_) {
    error = bank->store().check_restore(file);
    if (!error.empty())
      return {422, std::string("nothing restored: ") + bank->name() + ": " + error};
  }
  size_t skipped = 0;
  for (const BackupCounterRow &row : file.counters) {
    bool matched = false;
    for (SomfySlotBank *bank : this->banks_)
      matched = matched || bank->store().matches_counter(file, row);
    if (!matched) {
      ESP_LOGW(TAG, "Restore skips counter %s/%s: no slot uses it", row.ns.c_str(), row.key.c_str());
      skipped++;
    }
  }
  for (const BackupSlotRow &row : file.slots) {
    bool taken = false;
    for (SomfySlotBank *bank : this->banks_)
      taken = taken || bank->store().accepts(row.rec.protocol);
    if (!taken) {
      ESP_LOGW(TAG, "Restore skips slot %u (%s): no hub for this protocol", row.slot, row.rec.label.c_str());
      skipped++;
    }
  }

  // Pass 2: write.  Only storage failures can stop it now.
  RestoreCounts counts;
  for (SomfySlotBank *bank : this->banks_) {
    const bool ok = bank->store().apply_restore(file, counts, error);
    bank->after_restore();
    if (!ok)
      return {500, error + " (check the log)"};
  }
  std::string msg = "restored " + std::to_string(counts.slots) + " slots and " + std::to_string(counts.counters) +
                    " counters";
  if (skipped != 0)
    msg += ", skipped " + std::to_string(skipped) + " rows not on this node (see the log)";
  msg += "; reboot to update Home Assistant";
  ESP_LOGI(TAG, "%s", msg.c_str());
  return {200, msg};
}

// ===========================================================================
// Web task -> main loop hand-off
// ===========================================================================

namespace {
struct LoopCall {
  LoopCallPhase phase;
  SemaphoreHandle_t done{xSemaphoreCreateBinary()};
  ~LoopCall() {
    if (this->done != nullptr)
      vSemaphoreDelete(this->done);
  }
};
}  // namespace

bool SomfyWeb::run_on_loop(const std::function<void()> &job) {
  // Shared with the deferred lambda, which may outlive this call if cancelled.
  auto call = std::make_shared<LoopCall>();
  if (call->done == nullptr)
    return false;
  this->defer([call, &job]() {
    if (!call->phase.try_start())
      return;  // the caller gave up; `job` may already be gone
    job();
    xSemaphoreGive(call->done);
  });
  if (xSemaphoreTake(call->done, pdMS_TO_TICKS(LOOP_CALL_TIMEOUT_MS)) == pdTRUE)
    return true;
  if (call->phase.try_cancel()) {
    ESP_LOGW(TAG, "Main loop busy for %" PRIu32 " ms, web request dropped", LOOP_CALL_TIMEOUT_MS);
    return false;
  }
  // The loop started it just now: it is short, so wait it out.
  xSemaphoreTake(call->done, portMAX_DELAY);
  return true;
}

// ===========================================================================
// Handler (web server task)
// ===========================================================================

bool SomfyWebHandler::canHandle(AsyncWebServerRequest *request) const {
  const http_method m = request->method();
  if (m == HTTP_GET)
    return this->path_is_(request, "/somfy/app.js") || this->path_is_(request, "/somfy/style.css") ||
           this->path_is_(request, "/somfy/slots") || this->path_is_(request, "/somfy/backup.csv");
  if (m == HTTP_POST)
    return this->path_is_(request, "/somfy/slot") || this->path_is_(request, "/somfy/reboot") ||
           this->path_is_(request, "/somfy/restore");
  return false;
}

void SomfyWebHandler::handleRequest(AsyncWebServerRequest *request) {
  if (this->path_is_(request, "/somfy/app.js")) {
    request->send(200, "text/javascript", this->parent_->web_app_js());
    return;
  }
  if (this->path_is_(request, "/somfy/style.css")) {
    request->send(200, "text/css", this->parent_->web_style_css());
    return;
  }
  SomfyWeb::Result r;
  if (this->path_is_(request, "/somfy/slots")) {
    if (!this->parent_->run_on_loop([&]() { r = this->parent_->slots_json(); }))
      r = {503, "device busy, try again"};
    this->send_(request, r, r.status == 200 ? "application/json" : "text/plain");
    return;
  }
  if (this->path_is_(request, "/somfy/slot")) {
    std::vector<std::pair<std::string, std::string>> params;
    for (const char *name : SLOT_PARAMS) {
      if (request->hasArg(name))
        params.emplace_back(name, request->arg(name));
    }
    this->reset_();
    if (!this->parent_->run_on_loop([&]() { r = this->parent_->slot_action(params); }))
      r = {503, "device busy, nothing changed; try again"};
    this->send_(request, r, "text/plain");
    return;
  }
  if (this->path_is_(request, "/somfy/reboot")) {
    this->reset_();
    if (!this->parent_->run_on_loop([&]() { r = this->parent_->reboot(); }))
      r = {503, "device busy, try again"};
    this->send_(request, r, "text/plain");
    return;
  }
  if (this->path_is_(request, "/somfy/backup.csv")) {
    std::string body;
    if (!this->parent_->run_on_loop([&]() { r = this->parent_->build_backup(body); })) {
      request->send(503, "text/plain", "device busy, try again");
      return;
    }
    auto *resp = request->beginResponse(200, "text/csv", body);
    resp->addHeader("Content-Disposition", "attachment; filename=\"somfy-backup.csv\"");
    request->send(resp);
    return;
  }
  // POST /somfy/restore: the body arrived through handleBody().
  if (this->overflow_) {
    this->reset_();
    request->send(422, "text/plain", "backup too large");
    return;
  }
  const bool ran = this->parent_->run_on_loop([&]() { r = this->parent_->apply_backup(this->buf_); });
  this->reset_();
  if (!ran)
    r = {503, "device busy, nothing restored; try again"};
  this->send_(request, r, "text/plain");
}

void SomfyWebHandler::handleBody(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index,
                                 size_t total) {
  (void) request;
  (void) total;
  if (index == 0)
    this->reset_();
  if (this->buf_.size() + len > MAX_RESTORE_BYTES) {
    this->overflow_ = true;
    return;
  }
  this->buf_.append(reinterpret_cast<const char *>(data), len);
}

bool SomfyWebHandler::path_is_(AsyncWebServerRequest *request, const char *want) const {
  char buf[AsyncWebServerRequest::URL_BUF_SIZE];
  const StringRef path = request->url_to(buf);
  return path == StringRef(want);
}

void SomfyWebHandler::send_(AsyncWebServerRequest *request, const SomfyWeb::Result &r, const char *type) {
  request->send(r.status, type, r.body.c_str());
}

}  // namespace somfy
}  // namespace esphome

#endif  // USE_SOMFY_SLOTS
