// Host test for WorkerUtils::startThread(): a stop that comes while the thread
// is still in its init must still see a thread to join, and a thread that was
// never created must not look like one.
// Build and run:
//   c++ -std=c++20 -Wall -Wextra -Werror -Isrc tests/test_start_thread.cpp -pthread -o /tmp/t
//   /tmp/t

// Everything WorkerUtils.hpp includes comes in first, so the macro below
// reaches only startThread() itself. It lets the test make pthread_create()
// fail.
#include "stream/binary_semaphore.hpp"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <pthread.h>
#include <sys/time.h>
#include <thread>

static bool fail_create = false;
static int test_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                               void *(*entry)(void *), void *arg) {
  if (fail_create)
    return EAGAIN;
  return pthread_create(thread, attr, entry, arg);
}
#define pthread_create test_pthread_create

#include "util/WorkerUtils.hpp"

#undef pthread_create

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

  // No thread was created, so main's stop path must not try to join one.
  fail_create = true;
  CHECK(WorkerUtils::startThread(thread, running, worker, nullptr) == EAGAIN);
  CHECK(!running);
  fail_create = false;

  if (failures)
    return 1;
  std::printf("PASS: startThread marks the thread running before it starts, "
              "and not running when it fails\n");
  return 0;
}
