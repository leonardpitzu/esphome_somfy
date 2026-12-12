#pragma once

#include <cstdint>

#include "esphome/core/hal.h"

namespace esphome {

namespace setup_priority {
static constexpr float HARDWARE = 800.0f;
static constexpr float DATA = 600.0f;
}  // namespace setup_priority

class Component {
 public:
  virtual ~Component() = default;
  virtual void setup() {}
  virtual void loop() {}
  virtual void dump_config() {}
  virtual float get_setup_priority() const { return 0.0f; }
  // Lifecycle entry points the scheduler normally calls.
  void call_setup() { this->setup(); }
  void call() {
    if (!this->set_up_) {
      this->set_up_ = true;
      this->setup();
    } else {
      this->loop();
    }
  }

 private:
  bool set_up_{false};
};

}  // namespace esphome
