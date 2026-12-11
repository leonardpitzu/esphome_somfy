// Host-side tests for the web-to-main-loop hand-off (somfy_loop_call.h): a job
// handed to the loop must run once or be cancelled, never both and never twice,
// even when the loop starts it at the very moment the web handler gives up.
//   c++ -std=c++17 -pthread test_somfy_loop_call.cpp

#include "../../components/somfy/somfy_loop_call.h"

#include <cstdio>
#include <thread>

using namespace esphome::somfy;

namespace {
int failures = 0;
void expect(bool cond, const char *name) {
  std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
  if (!cond) failures++;
}

constexpr int RACE_ROUNDS = 20000;  // enough to hit both orders on a multi-core host
}  // namespace

int main() {
  {
    LoopCallPhase p;
    expect(p.try_start(), "start: a pending job may run");
    expect(!p.try_cancel(), "start: a running job cannot be cancelled");
    expect(!p.try_start(), "start: a job runs only once");
  }
  {
    LoopCallPhase p;
    expect(p.try_cancel(), "cancel: a pending job is cancelled");
    expect(!p.try_start(), "cancel: a cancelled job never runs");
    expect(!p.try_cancel(), "cancel: only once");
  }
  {
    int both = 0, neither = 0, started = 0;
    for (int i = 0; i < RACE_ROUNDS; i++) {
      LoopCallPhase p;
      bool s = false, c = false;
      std::thread loop([&]() { s = p.try_start(); });
      std::thread web([&]() { c = p.try_cancel(); });
      loop.join();
      web.join();
      both += s && c;
      neither += !s && !c;
      started += s;
    }
    std::printf("     race: started %d of %d\n", started, RACE_ROUNDS);
    expect(both == 0 && neither == 0, "race: exactly one side wins every time");
  }

  std::printf("\n%s\n", failures ? "SOME TESTS FAILED" : "ALL TESTS PASSED");
  return failures ? 1 : 0;
}
