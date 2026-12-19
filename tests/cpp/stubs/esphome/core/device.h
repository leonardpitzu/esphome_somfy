#pragma once
// Minimal Device (esphome/core/device.h): an id and a name the API sends to
// Home Assistant as a sub-device.

#include <cstdint>

namespace esphome {

class Device {
 public:
  void set_device_id(uint32_t device_id) { this->device_id_ = device_id; }
  uint32_t get_device_id() { return this->device_id_; }
  void set_name(const char *name) { this->name_ = name; }
  const char *get_name() { return this->name_; }

 protected:
  uint32_t device_id_{};
  const char *name_ = "";
};

}  // namespace esphome
