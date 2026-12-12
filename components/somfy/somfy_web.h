#pragma once

// The node's somfy web page: the component-served frontend, the remote slots
// and backup and restore.  Same surface as esphome_nice and esphome_electra
// (app.js, style.css, backup.csv, restore), plus the slot routes.  It replaces
// the earlier web_backup option and every HA action of the iohc manager:
// remotes are made, paired, linked and tuned here.
//   GET  /somfy/app.js      the frontend (webserver/app.js), embedded in firmware
//   GET  /somfy/style.css   its stylesheet (webserver/style.css)
//   GET  /somfy/slots       every bank's slots and heard remotes as JSON
//   POST /somfy/slot        ?bank=&slot=&action=[&field=value...] (query string)
//   POST /somfy/reboot      so new or renamed slots reach Home Assistant
//   GET  /somfy/backup.csv  every slot and counter (somfy_record.h)
//   POST /somfy/restore     a downloaded file; validated whole, counters never go back
//
// Handlers run in the web server's task, but slot records and rolling codes
// belong to the main loop (every press writes them there), so each job is
// handed to the loop with run_on_loop; a busy loop answers 503 and changes
// nothing.  The parameters are copied out of the request first, so the loop
// never touches the request object.
//
// The IDF web server delivers a non-multipart POST body to handleBody() in
// chunks (the multipart path is OTA-only in ESPHome), so the page uploads the
// backup as application/octet-stream and it is accumulated here.

#include "esphome/core/defines.h"

#ifdef USE_SOMFY_SLOTS

#include "esphome/components/web_server_base/web_server_base.h"
#include "esphome/core/component.h"
#include "esphome/core/string_ref.h"

#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "somfy_slots.h"

namespace esphome {
namespace somfy {

class SomfyWeb : public Component {
 public:
  struct Result {
    int status{200};
    std::string body;
  };

  void setup() override;
  void dump_config() override;

  void set_web_server_base(web_server_base::WebServerBase *base) { this->web_server_base_ = base; }
  void set_web_app_js(const char *js) { this->web_app_js_ = js; }
  void set_web_style_css(const char *css) { this->web_style_css_ = css; }
  void add_bank(SomfySlotBank *bank) { this->banks_.push_back(bank); }
  const char *web_app_js() const { return this->web_app_js_; }
  const char *web_style_css() const { return this->web_style_css_; }

  // ----- main loop only (see run_on_loop) -----
  Result slots_json();
  Result slot_action(const std::vector<std::pair<std::string, std::string>> &params);
  Result reboot();
  Result build_backup(std::string &body);
  Result apply_backup(const std::string &body);

  /// Run `job` on the main loop and wait for it; false (job never run) if the
  /// loop does not take it within the deadline.
  bool run_on_loop(const std::function<void()> &job);

 protected:
  SomfySlotBank *bank_(const std::string &name);

  web_server_base::WebServerBase *web_server_base_{nullptr};
  const char *web_app_js_{""};
  const char *web_style_css_{""};
  std::vector<SomfySlotBank *> banks_;
};

class SomfyWebHandler : public AsyncWebHandler {
 public:
  explicit SomfyWebHandler(SomfyWeb *parent) : parent_(parent) {}

  /// Cap on an uploaded backup: 32 slots per bank with full rows are ~12 KB.
  static constexpr size_t MAX_RESTORE_BYTES = 16384;

  bool canHandle(AsyncWebServerRequest *request) const override;
  void handleRequest(AsyncWebServerRequest *request) override;
  void handleBody(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) override;

 protected:
  bool path_is_(AsyncWebServerRequest *request, const char *want) const;
  void send_(AsyncWebServerRequest *request, const SomfyWeb::Result &r, const char *type);
  void reset_() {
    this->buf_.clear();
    this->overflow_ = false;
  }

  SomfyWeb *parent_;
  std::string buf_;
  bool overflow_{false};
};

}  // namespace somfy
}  // namespace esphome

#endif  // USE_SOMFY_SLOTS
