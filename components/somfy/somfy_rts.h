#pragma once

#include "esphome/core/defines.h"

#ifdef USE_SOMFY_RTS

#include "somfy_hub_rts.h"
#include "NVSRollingCodeStorage.h"
#include "rx_sync_animator.h"
#include "somfy_time_based_cover.h"
#include "esphome/core/automation.h"
#include "esphome/core/component.h"
#include <array>
#include <cinttypes>
#include <cstddef>
#include <functional>
#include <memory>
#include <vector>
#include <algorithm>
#include <string>

namespace esphome {
namespace somfy {

// Helper class to attach cover functions to the time based cover triggers
template <typename... Ts> class SomfyCoverAction : public Action<Ts...> {
public:
  std::function<void(Ts...)> callback;
  explicit SomfyCoverAction(std::function<void(Ts...)> callback)
      : callback(callback) {}
  void play(Ts... x) override {
    if (callback)
      callback(x...);
  }
};

class SomfyCover : public SomfyTimeBasedCover {
public:
  void setup() override;
  void loop() override;
  void dump_config() override;

  void set_hub(SomfyRtsHub *hub) { this->hub_ = hub; }

  void add_receive_remote_code(uint32_t code) {
    auto it = std::lower_bound(this->receive_remote_codes_.begin(), this->receive_remote_codes_.end(), code);
    if (it == this->receive_remote_codes_.end() || *it != code)
      this->receive_remote_codes_.insert(it, code);
  }
  void clear_receive_remote_codes() { this->receive_remote_codes_.clear(); }
  void set_remote_code(uint32_t code) { this->remote_code_ = code; }
  /// Rolling-code counter; safe after setup (the old NVS handle is closed).
  void reconfigure_storage(const std::string &ns, const std::string &key);
  void set_initial_rolling_code(uint16_t code) { this->initial_rolling_code_ = code; }
  void set_repeat_count(int count) { this->repeat_count_ = count; }
  /// A disabled cover (an empty slot) neither transmits nor follows remotes.
  void set_enabled(bool enabled) { this->enabled_ = enabled; }

  uint32_t get_remote_code() const { return this->remote_code_; }
  /// Next rolling code to send; 0 when unreadable or before setup().
  uint16_t peek_next_rolling_code() const;
  /// Make `next_code` the next one sent; false if it was not stored.
  bool seed_rolling_code(uint16_t next_code);
  /// PROG: pairs this virtual remote with a motor in programming mode.
  void send_prog();

  /// The slot bank drives the cover's lifecycle instead of the scheduler.
  // call() runs setup() on its first invocation and moves the component state
  // on, so the following runtime_loop() calls reach loop() and not setup() again.
  void runtime_setup() { this->call(); }
  void runtime_loop() { this->call(); }

  cover::CoverTraits get_traits() override;

protected:
  void control(const cover::CoverCall &call) override;

  // Hub reference (owns radio)
  SomfyRtsHub *hub_{nullptr};

  // Per-device config
  uint32_t remote_code_{0};
  std::string storage_namespace_;
  std::string storage_key_;
  uint16_t initial_rolling_code_{1};
  int repeat_count_{4};
  bool enabled_{true};

  // Rolling code storage
  std::unique_ptr<NVSRollingCodeStorage> storage_;

  // RX state (for keeping HA in sync with physical remotes)
  std::vector<uint32_t> receive_remote_codes_;  // sorted; empty follows none

  // Physical-remote UI animation state.
  RxSyncAnimator rx_sync_;

  // RX handler (registered on hub)
  void on_rts_frame_(const RtsDecodedFrame &frame);
  bool is_allowed_remote_(uint32_t code) const;
  void start_rx_sync_(cover::CoverOperation op);
  void stop_rx_sync_();

  // TX
  void log_and_send_(const char *label, RtsCommand cmd);
  void build_frame(std::array<uint8_t, 7> &bytes, RtsCommand command, uint16_t code);
  void send_command(RtsCommand command);
  void open();
  void close();
  void stop();

  // Automations
  std::unique_ptr<Automation<>> automationTriggerUp_{nullptr};
  std::unique_ptr<SomfyCoverAction<>> actionTriggerUp_{nullptr};
  std::unique_ptr<Automation<>> automationTriggerDown_{nullptr};
  std::unique_ptr<SomfyCoverAction<>> actionTriggerDown_{nullptr};
  std::unique_ptr<Automation<>> automationTriggerStop_{nullptr};
  std::unique_ptr<SomfyCoverAction<>> actionTriggerStop_{nullptr};
};

} // namespace somfy
} // namespace esphome

#endif  // USE_SOMFY_RTS
