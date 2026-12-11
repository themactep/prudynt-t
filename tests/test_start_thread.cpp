// Host test for WorkerUtils::startThread(): a stop that comes while the thread
// is still in its init must still see a thread to join.
// Build and run:
//   c++ -std=c++20 -Wall -Wextra -Werror -Isrc tests/test_start_thread.cpp -pthread -o /tmp/t
//   /tmp/t

#include "util/WorkerUtils.hpp"

#include <atomic>
#include <cstdio>
#include <thread>

namespace {

int failures = 0;

void check(bool cond, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL: tests/test_start_thread.cpp:%d\n", line);
    ++failures;
  }
}

#define CHECK(cond) check((cond), __LINE__)

std::atomic<bool> running{false};
std::atomic<bool> init_done{false};
std::atomic<int> loops{0};

void *worker(void *) {
  while (!init_done)
    std::this_thread::yield();
  while (running) {
    ++loops;
    std::this_thread::yield();
  }
  return nullptr;
}

} // namespace

int main() {
  pthread_t thread;
  CHECK(WorkerUtils::startThread(thread, running, worker, nullptr) == 0);

  // The worker is still in init. main's stop path joins only if this is set.
  CHECK(running);
  running = false;
  init_done = true;
  CHECK(pthread_join(thread, nullptr) == 0);
  CHECK(loops == 0);

  if (failures)
    return 1;
  std::printf("PASS: startThread marks the thread running before it starts\n");
  return 0;
}
