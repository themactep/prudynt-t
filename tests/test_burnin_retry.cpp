// Host test for the retry pacing of the burned-in timestamp region.
// Build and run:
//   c++ -std=c++20 -Wall -Wextra -Werror -Isrc tests/test_burnin_retry.cpp
//       -o /tmp/test_burnin_retry
//   /tmp/test_burnin_retry
//
// The OSD thread is modelled as one tick per second; the IMP calls are
// replaced by an attempt that fails a set number of times and then succeeds.

#include "video/BurninRetry.hpp"

#include <cstdio>
#include <vector>

namespace {

int failures = 0;

void check(bool cond, int line, const char *what) {
  if (!cond) {
    std::fprintf(stderr, "FAIL: tests/test_burnin_retry.cpp:%d %s\n", line,
                 what);
    ++failures;
  }
}

#define CHECK(cond) check((cond), __LINE__, #cond)

struct Run {
  std::vector<unsigned> attempts; // ticks on which an attempt ran
  std::vector<unsigned> logged;   // failure numbers that were logged
  bool up = false;
};

// Drives the schedule the way OSD::updateTimestampOverlay does: an attempt
// only when due(), failed() on failure, reset() on success.
Run drive(BurninRetry &r, unsigned ticks, unsigned fail_first) {
  Run run;
  unsigned tried = 0;
  for (unsigned t = 0; t < ticks; ++t) {
    if (run.up || !r.due())
      continue;
    run.attempts.push_back(t);
    if (tried++ < fail_first) {
      if (r.failed())
        run.logged.push_back(r.failures());
    } else {
      r.reset();
      run.up = true;
    }
  }
  return run;
}

} // namespace

int main() {
  // A fresh schedule attempts on the first tick and on every tick until a
  // failure is recorded.
  {
    BurninRetry r;
    CHECK(r.due());
    CHECK(r.due());
    CHECK(r.failures() == 0);
    CHECK(r.delay() == 0);
  }

  // Delays double from 1 and stop at the cap.
  {
    BurninRetry r;
    const unsigned want[] = {1, 2, 4, 8, 16, 32, 60, 60, 60};
    for (unsigned w : want) {
      r.failed();
      CHECK(r.delay() == w);
    }
    CHECK(r.failures() == 9);
  }

  // The attempt ticks follow the delays exactly: a delay of d means the next
  // attempt runs d ticks after the failed one.
  {
    BurninRetry r;
    Run run = drive(r, 400, 1000);
    const std::vector<unsigned> want = {0,  1,   3,   7,   15,  31,
                                        63, 123, 183, 243, 303, 363};
    CHECK(run.attempts == want);
    CHECK(!run.up);
  }

  // A region that fails twice comes up on the third attempt, at tick 3, and
  // a success puts the schedule back to fresh.
  {
    BurninRetry r;
    Run run = drive(r, 100, 2);
    CHECK((run.attempts == std::vector<unsigned>{0, 1, 3}));
    CHECK(run.up);
    CHECK(r.failures() == 0);
    CHECK(r.delay() == 0);
    CHECK(r.due());
  }

  // A permanent failure is bounded: one attempt a minute once capped, and the
  // log gets the first seven failures then one line an hour.
  {
    BurninRetry r;
    const unsigned day = 24 * 60 * 60;
    Run run = drive(r, day, ~0u);
    CHECK(run.attempts.size() <= day / BurninRetry::kMaxDelay + 7);
    CHECK(run.attempts.size() >= day / BurninRetry::kMaxDelay);
    CHECK(run.logged.size() >= 7 + 22);
    CHECK(run.logged.size() <= 7 + 24);
    CHECK(run.logged.size() >= 9);
    if (run.logged.size() >= 9) {
      CHECK(
          (std::vector<unsigned>(run.logged.begin(), run.logged.begin() + 9) ==
           std::vector<unsigned>{1, 2, 3, 4, 5, 6, 7, 67, 127}));
    }
    for (size_t i = 1; i < run.attempts.size(); ++i)
      CHECK(run.attempts[i] - run.attempts[i - 1] <= BurninRetry::kMaxDelay);
  }

  // Switching burn-in off resets the schedule, so switching it back on
  // attempts at once even in the middle of a long wait.
  {
    BurninRetry r;
    for (int i = 0; i < 8; ++i)
      r.failed();
    CHECK(!r.due());
    r.reset();
    CHECK(r.due());
    CHECK(r.failures() == 0);
    r.failed();
    CHECK(r.delay() == 1); // the doubling starts again from 1
    CHECK(r.failed());     // and the first failures are logged again
  }

  if (failures) {
    std::fprintf(stderr, "%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("test_burnin_retry: all checks passed\n");
  return 0;
}
