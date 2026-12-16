#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace esphome {
namespace remote_base {

using RawTimings = std::vector<int32_t>;
// ESPHome 2026.12+: received timings arrive as a read-only view.
using RawTimingsView = std::span<const int32_t>;

class RemoteTransmitData {
 public:
  void set_data(const RawTimings &data) { this->data_ = data; }
  const RawTimings &get_data() const { return this->data_; }

 protected:
  RawTimings data_;
};

class RemoteReceiveData {
 public:
  explicit RemoteReceiveData(const RawTimings &data) : data_(data) {}
  RawTimingsView get_raw_data() const { return this->data_; }

 protected:
  RawTimings data_;
};

class RemoteReceiverListener {
 public:
  virtual ~RemoteReceiverListener() = default;
  virtual bool on_receive(RemoteReceiveData data) = 0;
};

class RemoteReceiverBase {
 public:
  virtual ~RemoteReceiverBase() = default;
  void register_listener(RemoteReceiverListener *listener) { this->listeners.push_back(listener); }

  // Public here, protected in real ESPHome, so the suites can assert on it.
  std::vector<RemoteReceiverListener *> listeners;
};

}  // namespace remote_base
}  // namespace esphome
