// Collects every piece of stored state for the web backup (see somfy_web_backup.h).
#include "somfy_web_backup.h"

#ifdef USE_SOMFY_WEB_BACKUP

#include "esphome/core/log.h"

#include <cinttypes>
#include <memory>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "somfy_loop_call.h"
#ifdef USE_SOMFY_RTS
#include "somfy_rts.h"
#endif
#ifdef USE_SOMFY_IOHC
#include "somfy_iohc.h"
#endif

namespace esphome {
namespace somfy {

static const char *const TAG = "somfy.web_backup";
static const uint32_t LOOP_CALL_TIMEOUT_MS = 2000;

void SomfyWebBackup::setup() {
  if (this->web_server_base_ != nullptr)
    this->web_server_base_->add_handler(new SomfyBackupHandler(this));  // NOLINT: owned by the web server
}

void SomfyWebBackup::dump_config() {
  ESP_LOGCONFIG(TAG,
                "Somfy web backup:\n"
                "  RTS covers: %u\n"
                "  io-homecontrol covers: %u\n"
                "  Managed slots: %s",
                static_cast<unsigned>(this->rts_covers_.size()), static_cast<unsigned>(this->iohc_covers_.size()),
                YESNO(this->managed_ != nullptr));
}

// ---------------------------------------------------------------------------
//  Backup / restore
// ---------------------------------------------------------------------------

SomfyWebBackup::Result SomfyWebBackup::build_backup(std::string &body) {
  if (this->managed_ != nullptr) {
    const std::string why = this->managed_->backup_blocked();
    if (!why.empty())
      return {false, "busy, try again later: " + why};
  }
  body = SOMFY_BACKUP_HEADER;
#ifdef USE_SOMFY_RTS
  for (SomfyCover *cover : this->rts_covers_) {
    CounterRow row;
    row.kind = CounterKind::RTS;
    row.key = cover->get_storage_key();
    row.ns = cover->get_storage_namespace();
    row.remote_code = cover->get_remote_code();
    row.counter = cover->peek_next_rolling_code();
    row.has_counter = row.counter != 0;
    body += somfy_counter_line(row);
  }
#endif
#ifdef USE_SOMFY_IOHC
  for (SomfyIohcCover *cover : this->iohc_covers_) {
    CounterRow row;
    row.kind = CounterKind::IOHC;
    row.key = cover->get_storage_key();
    row.ns = cover->get_storage_namespace();
    row.remote_code = cover->get_remote_code();
    row.counter = cover->peek_next_rolling_code();
    row.has_counter = row.counter != 0;
    body += somfy_counter_line(row);
  }
#endif
  if (this->managed_ != nullptr)
    this->managed_->append_backup(body);
  return {true, ""};
}

SomfyWebBackup::Result SomfyWebBackup::apply_backup(const std::string &body) {
  BackupFile file;
  std::string error;
  if (!somfy_backup_parse(body, file, error))
    return {false, "nothing restored: " + error};

  // Pass 1: decide every write; nothing is stored until the whole file passed.
  std::vector<std::function<bool()>> counter_writes;
  std::vector<std::string> counter_names;
  size_t skipped = 0;
  for (const CounterRow &row : file.counters) {
    std::function<bool()> write;
    bool id_matches = false;
#ifdef USE_SOMFY_RTS
    if (row.kind == CounterKind::RTS) {
      for (SomfyCover *cover : this->rts_covers_) {
        if (row.ns == cover->get_storage_namespace() && row.key == cover->get_storage_key()) {
          id_matches = row.remote_code == cover->get_remote_code();
          const uint16_t code = row.counter;
          write = [cover, code]() { return cover->seed_rolling_code(code); };
        }
      }
    }
#endif
#ifdef USE_SOMFY_IOHC
    if (row.kind == CounterKind::IOHC) {
      for (SomfyIohcCover *cover : this->iohc_covers_) {
        if (row.ns == cover->get_storage_namespace() && row.key == cover->get_storage_key()) {
          id_matches = row.remote_code == cover->get_remote_code();
          const uint16_t code = row.counter;
          write = [cover, code]() { return cover->runtime_seed_rolling_code(code); };
        }
      }
    }
#endif
    if (!write || !id_matches || !row.has_counter) {
      ESP_LOGW(TAG, "restore skips %s/%s: %s", row.ns.c_str(), row.key.c_str(),
               !write ? "no such cover here" : !id_matches ? "remote code differs from the YAML" : "empty counter");
      skipped++;
      continue;
    }
    counter_writes.push_back(write);
    counter_names.push_back(row.ns + "/" + row.key);
  }
  const bool has_managed_rows = !file.slots.empty() || !file.aliases.empty();
  const bool apply_managed = has_managed_rows && this->managed_ != nullptr;
  if (has_managed_rows && this->managed_ == nullptr) {
    ESP_LOGW(TAG, "restore skips the slot and alias rows: no io-homecontrol manager here");
    skipped += file.slots.size() + file.aliases.size();
  }
  if (apply_managed) {
    const std::string why = this->managed_->backup_blocked();
    if (!why.empty())
      return {false, "nothing restored, busy: " + why};
    if (!this->managed_->check_restore(file, error))
      return {false, "nothing restored: " + error};
  }

  // Pass 2: write.  Only storage failures can stop it now.
  size_t written = 0;
  for (size_t i = 0; i < counter_writes.size(); i++) {
    if (!counter_writes[i]())
      return {false, "storage write failed at " + counter_names[i] + " after " + std::to_string(written) +
                         " restored rows; check the log"};
    written++;
  }
  if (apply_managed) {
    if (!this->managed_->apply_restore(file, error))
      return {false, error + " (after " + std::to_string(written) + " restored counter rows)"};
    written += file.slots.size() + file.aliases.size();
  }
  std::string msg = "restored " + std::to_string(written) + " rows";
  if (skipped != 0)
    msg += ", skipped " + std::to_string(skipped) + " not on this node (see the log)";
  ESP_LOGI(TAG, "%s", msg.c_str());
  return {true, msg};
}

// ---------------------------------------------------------------------------
//  Web task -> main loop hand-off
// ---------------------------------------------------------------------------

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

bool SomfyWebBackup::run_on_loop(const std::function<void()> &job) {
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
    ESP_LOGW(TAG, "main loop busy for %" PRIu32 " ms, web request dropped", LOOP_CALL_TIMEOUT_MS);
    return false;
  }
  // The loop started it just now: it is short, so wait it out.
  xSemaphoreTake(call->done, portMAX_DELAY);
  return true;
}

}  // namespace somfy
}  // namespace esphome

#endif  // USE_SOMFY_WEB_BACKUP
