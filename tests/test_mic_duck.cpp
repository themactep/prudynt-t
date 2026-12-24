// Host test for MicDuck: the mic mutes from the moment audible speaker audio
// is queued until it has finished playing plus the hold window.
// Build and run:
//   c++ -std=c++20 -Wall -Wextra -Werror -Isrc tests/test_mic_duck.cpp
//       -o /tmp/test_mic_duck
//   /tmp/test_mic_duck

#include "audio/MicDuck.hpp"

#include <cstdio>
#include <vector>

namespace {

int failures = 0;

void check(bool cond, int line, const char *what) {
  if (!cond) {
    std::fprintf(stderr, "FAIL: tests/test_mic_duck.cpp:%d %s\n", line, what);
    ++failures;
  }
}

#define CHECK(cond) check((cond), __LINE__, #cond)

constexpr int kRate = 16000;
constexpr size_t kChunk = 320; // 20 ms at 16 kHz
const std::vector<int16_t> kLoud(kChunk, 8000);
const std::vector<int16_t> kQuiet(kChunk, 100);

void queue(MicDuck &d, int64_t now, const std::vector<int16_t> &s) {
  d.queued(now, s.data(), s.size(), kRate);
}

} // namespace

int main() {
  // Nothing played yet: never muted, even with a long hold.
  {
    MicDuck d;
    CHECK(!d.muted(0, 5000));
    CHECK(!d.muted(MicDuck::clock_ms(), 5000));
  }

  // The output queue accepts audio faster than real time: 50 chunks (1 s)
  // queued at t=1000 play until t=2000, so the mic stays muted until 2000
  // plus the hold, not just until the last send.
  {
    MicDuck d;
    for (int i = 0; i < 50; ++i)
      queue(d, 1000, kLoud);
    CHECK(d.muted(1000, 400));
    CHECK(d.muted(2399, 400));
    CHECK(!d.muted(2400, 400));
    CHECK(d.muted(1999, 0));
    CHECK(!d.muted(2000, 0));
  }

  // Quiet audio (below about -40 dBFS) does not mute the mic, but still
  // takes its place in the queue ahead of later audible audio.
  {
    MicDuck d;
    for (int i = 0; i < 10; ++i)
      queue(d, 1000, kQuiet);
    CHECK(!d.muted(1000, 400));
    queue(d, 1000, kLoud); // plays 1200..1220
    CHECK(d.muted(1619, 400));
    CHECK(!d.muted(1620, 400));
  }

  // After the queue drains, new audio starts from now, not the old end.
  {
    MicDuck d;
    queue(d, 1000, kLoud);
    queue(d, 5000, kLoud); // plays 5000..5020
    CHECK(d.muted(5019, 0));
    CHECK(!d.muted(5020, 0));
  }

  // A flush drops queued audio: only the hold remains from the flush time.
  {
    MicDuck d;
    for (int i = 0; i < 50; ++i)
      queue(d, 1000, kLoud);
    d.flushed(1100);
    CHECK(d.muted(1499, 400));
    CHECK(!d.muted(1500, 400));
    queue(d, 1600, kLoud); // queue restarts at now
    CHECK(d.muted(1619, 0));
    CHECK(!d.muted(1620, 0));
  }

  // Peak detection works on negative samples too.
  {
    const int16_t neg[] = {0, -329, 0};
    const int16_t edge[] = {328, -328};
    CHECK(MicDuck::audible(neg, 3));
    CHECK(!MicDuck::audible(edge, 2));
  }

  if (failures) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  std::printf("test_mic_duck: ok\n");
  return 0;
}
