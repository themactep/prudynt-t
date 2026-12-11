// Host test for StartGate, which keeps lazy JPEG starts out of a video restart.
// Build and run:
//   c++ -std=c++20 -Wall -Wextra -Werror -Isrc tests/test_start_gate.cpp -pthread -o /tmp/t
//   /tmp/t

#include "video/StartGate.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

namespace {

int failures = 0;

void check(bool cond, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL: tests/test_start_gate.cpp:%d\n", line);
    ++failures;
  }
}

#define CHECK(cond) check((cond), __LINE__)

} // namespace

int main() {
  StartGate gate;
  CHECK(!gate.enter().owns_lock()); // closed until video is up
  gate.allow();
  CHECK(gate.enter().owns_lock());

  // block() must not return while a start is still in progress.
  std::atomic<bool> entered{false};
  std::atomic<bool> started{false};
  std::thread starter([&] {
    auto lock = gate.enter();
    entered = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    started = true;
  });
  while (!entered)
    std::this_thread::yield();
  gate.block();
  CHECK(started);
  starter.join();

  CHECK(!gate.enter().owns_lock());
  gate.allow();
  CHECK(gate.enter().owns_lock());

  if (failures)
    return 1;
  std::printf("PASS: StartGate refuses starts while blocked and waits for one "
              "in progress\n");
  return 0;
}
