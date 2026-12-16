#pragma once

#include "esphome/core/hal.h"

#include <cstdint>
#include <string>
#include <vector>

namespace esphome {

class Application {
 public:
  uint32_t get_loop_component_start_time() const { return millis(); }

  void safe_reboot() { this->reboots++; }

  int reboots{0};
};

extern Application App;

}  // namespace esphome
