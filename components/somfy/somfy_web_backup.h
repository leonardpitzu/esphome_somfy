#pragma once

// Web-server backup/restore and the component-served frontend for somfy, the
// same surface as esphome_nice's and esphome_electra's.  Compiled only when a
// node opts in with `web_backup: true` on one somfy hub (codegen define
// USE_SOMFY_WEB_BACKUP, which also implies a web_server is present).  It
// registers one AsyncWebHandler on the web server base:
//   GET  /somfy/app.js      the frontend (webserver/app.js), embedded in firmware
//   GET  /somfy/style.css   its stylesheet (webserver/style.css)
//   GET  /somfy/backup.csv  every rolling code, slot and alias as one CSV file
//   POST /somfy/restore     a previously downloaded (optionally hand-edited) file
//
// The device replaces the stock dashboard by pointing web_server's js_url/css_url
// at /somfy/app.js and /somfy/style.css; that page renders the node's entities
// live (from /events) and adds a Backup & restore card driving the two routes.
//
// Unlike nice and electra, the state is spread over several components (the
// YAML covers of every hub and the io-homecontrol manager), so it is collected
// here in one SomfyWebBackup rather than on a hub.  The file format is in
// somfy_record.h.  Restore is validated whole, against what is stored, before
// anything is written: a slot holding another controller fails the restore.
//
// Handlers run in the web server's task, but rolling codes and slot records
// belong to the main loop (every press writes them there), so backup and
// restore are handed to the loop with run_on_loop; a busy loop answers 503 and
// changes nothing.
//
// The IDF web server delivers a non-multipart POST body to handleBody() in
// chunks (the multipart handleUpload path is OTA-only in ESPHome), so the page
// uploads the file as application/octet-stream and we accumulate it ourselves.

#include "esphome/core/defines.h"

#ifdef USE_SOMFY_WEB_BACKUP

#include "esphome/components/web_server_base/web_server_base.h"
#include "esphome/core/component.h"
#include "esphome/core/string_ref.h"

#include <functional>
#include <string>
#include <vector>

#include "somfy_record.h"

namespace esphome {
namespace somfy {

class SomfyCover;
class SomfyIohcCover;

class SomfyWebBackup : public Component {
 public:
  struct Result {
    bool ok{false};
    std::string message;
  };

  void setup() override;
  void dump_config() override;

  void set_web_server_base(web_server_base::WebServerBase *base) { this->web_server_base_ = base; }
  void set_web_app_js(const char *js) { this->web_app_js_ = js; }
  void set_web_style_css(const char *css) { this->web_style_css_ = css; }
  const char *web_app_js() const { return this->web_app_js_; }
  const char *web_style_css() const { return this->web_style_css_; }

  void add_rts_cover(SomfyCover *cover) { this->rts_covers_.push_back(cover); }
  void add_iohc_cover(SomfyIohcCover *cover) { this->iohc_covers_.push_back(cover); }
  void set_managed_source(ManagedBackupSource *source) { this->managed_ = source; }

  /// The v2 CSV of everything this node stores into `body`; fails while the
  /// manager is mid-transaction.  Main loop only (see run_on_loop).
  Result build_backup(std::string &body);
  /// Parse a backup body, check it against what is stored, then write the rows
  /// this node owns.  Rows for covers this node does not have, or whose
  /// remote code differs from the YAML, are skipped.  Main loop only.
  Result apply_backup(const std::string &body);
  /// Run `job` on the main loop and wait for it; false (job never run) if the
  /// loop does not take it within the deadline.
  bool run_on_loop(const std::function<void()> &job);

 protected:
  web_server_base::WebServerBase *web_server_base_{nullptr};
  const char *web_app_js_{""};
  const char *web_style_css_{""};
  std::vector<SomfyCover *> rts_covers_;
  std::vector<SomfyIohcCover *> iohc_covers_;
  ManagedBackupSource *managed_{nullptr};
};

class SomfyBackupHandler : public AsyncWebHandler {
 public:
  explicit SomfyBackupHandler(SomfyWebBackup *parent) : parent_(parent) {}

  // The upload body can be large if someone POSTs junk; cap it.  A full node
  // (32 slots, 32 aliases of 32 controllers, a few YAML covers) is ~13 KB.
  static constexpr size_t MAX_RESTORE_BYTES = 16384;

  bool canHandle(AsyncWebServerRequest *request) const override {
    const http_method m = request->method();
    if (m == HTTP_GET)
      return this->path_is_(request, "/somfy/app.js") || this->path_is_(request, "/somfy/style.css") ||
             this->path_is_(request, "/somfy/backup.csv");
    if (m == HTTP_POST)
      return this->path_is_(request, "/somfy/restore");
    return false;
  }

  void handleRequest(AsyncWebServerRequest *request) override {
    if (request->method() == HTTP_GET) {
      if (this->path_is_(request, "/somfy/app.js")) {
        request->send(200, "text/javascript", this->parent_->web_app_js());
      } else if (this->path_is_(request, "/somfy/style.css")) {
        request->send(200, "text/css", this->parent_->web_style_css());
      } else {  // /somfy/backup.csv
        std::string body;
        SomfyWebBackup::Result r;
        if (!this->parent_->run_on_loop([&]() { r = this->parent_->build_backup(body); })) {
          request->send(503, "text/plain", "device busy, try again");
          return;
        }
        if (!r.ok) {
          request->send(409, "text/plain", r.message.c_str());
          return;
        }
        auto *resp = request->beginResponse(200, "text/csv", body);
        resp->addHeader("Content-Disposition", "attachment; filename=\"somfy-backup.csv\"");
        request->send(resp);
      }
      return;
    }

    // POST /somfy/restore: the body arrived through handleBody().
    if (this->overflow_) {
      this->reset_();
      request->send(422, "text/plain", "backup too large");
      return;
    }
    SomfyWebBackup::Result r;
    const bool ran = this->parent_->run_on_loop([&]() { r = this->parent_->apply_backup(this->buf_); });
    this->reset_();
    if (!ran) {
      request->send(503, "text/plain", "device busy, nothing restored; try again");
      return;
    }
    request->send(r.ok ? 200 : 422, "text/plain", r.message.c_str());
  }

  void handleBody(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) override {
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

 protected:
  bool path_is_(AsyncWebServerRequest *request, const char *want) const {
    char buf[AsyncWebServerRequest::URL_BUF_SIZE];
    const StringRef path = request->url_to(buf);
    return path == StringRef(want);
  }

  void reset_() {
    this->buf_.clear();
    this->overflow_ = false;
  }

  SomfyWebBackup *parent_;
  std::string buf_;
  bool overflow_{false};
};

}  // namespace somfy
}  // namespace esphome

#endif  // USE_SOMFY_WEB_BACKUP
