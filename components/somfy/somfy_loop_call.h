#pragma once

// Hand-off state of one job a web handler passes to the main loop. Backup and
// restore touch the rolling codes and slot records, which the main loop also
// writes on every press and pairing, so they must run on the loop task; the handler waits for the job with a
// deadline. Whoever moves the job out of PENDING first wins: the loop starts it,
// or the handler cancels it at the deadline, so a job runs once or never and a
// late job can never run after the handler has returned. Pure, host-tested.

#include <atomic>
#include <cstdint>

namespace esphome {
namespace somfy {

class LoopCallPhase {
 public:
  /// The loop's side: true if the job may run now.
  bool try_start() { return this->move_(PENDING, RUNNING); }
  /// The waiting side at its deadline: true if the job will never run.
  bool try_cancel() { return this->move_(PENDING, CANCELLED); }

 protected:
  enum : uint8_t { PENDING, RUNNING, CANCELLED };
  std::atomic<uint8_t> phase_{PENDING};

  bool move_(uint8_t from, uint8_t to) { return this->phase_.compare_exchange_strong(from, to); }
};

}  // namespace somfy
}  // namespace esphome
