#pragma once

#include "esphome/core/hal.h"

#include <cstdint>
#include <string>
#include <vector>

namespace esphome {

class Application {
 public:
  uint32_t get_loop_component_start_time() const { return millis(); }

  /// Records runtime entity registrations, as the slot banks make them.
  struct Registered {
    const void *obj;
    const char *name;  ///< the pointer the entity keeps, not a copy
    uint32_t hash;
    uint32_t fields;
  };
  template<typename T> void register_cover(T *obj, const char *name, uint32_t hash, uint32_t fields) {
    this->covers.push_back({obj, name, hash, fields});
  }
  void safe_reboot() { this->reboots++; }

  std::vector<Registered> covers;
  int reboots{0};
};

extern Application App;

}  // namespace esphome
