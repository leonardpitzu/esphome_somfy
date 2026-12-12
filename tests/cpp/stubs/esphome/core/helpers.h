#pragma once

#include <cstddef>
#include <cstdint>
#include <utility>

namespace esphome {

template<typename T> class optional {
 public:
  optional() = default;
  optional(const T &value) : value_(value), has_value_(true) {}  // NOLINT
  bool has_value() const { return this->has_value_; }
  const T &operator*() const { return this->value_; }
  T *operator->() { return &this->value_; }

 protected:
  T value_{};
  bool has_value_{false};
};

template<typename T> T clamp(T value, T min, T max) {
  if (value < min)
    return min;
  if (value > max)
    return max;
  return value;
}

/// Any stable hash will do on the host; the tests compare against this one.
inline uint32_t fnv1_hash_object_id(const char *str, size_t len) {
  uint32_t hash = 2166136261UL;
  for (size_t i = 0; i < len; i++)
    hash = (hash * 16777619UL) ^ static_cast<uint8_t>(str[i]);
  return hash;
}

}  // namespace esphome
