// Host test for the video-loss predicates the RTSP drain loop uses.
// Build and run:
//   c++ -std=c++20 -Wall -Wextra -Werror -Isrc tests/test_video_loss.cpp
//       -o /tmp/test_video_loss
//   /tmp/test_video_loss

#include "network/rtsp/VideoLoss.hpp"

#include <cstdio>

using namespace simple_rtsp;

namespace {

int failures = 0;

void check(bool cond, int line, const char *what) {
  if (!cond) {
    std::fprintf(stderr, "FAIL: tests/test_video_loss.cpp:%d %s\n", line, what);
    ++failures;
  }
}

#define CHECK(cond) check((cond), __LINE__, #cond)

} // namespace

int main() {
  CHECK(!watermarked(100, 100, false));
  CHECK(watermarked(101, 100, false));
  CHECK(!watermarked(999, 100, true)); // parameter sets and SEI still pass

  CHECK(!congested(0, 0, false));    // no tap, no congestion
  CHECK(!congested(25, 100, false)); // exactly 25% is not congested
  CHECK(congested(26, 100, false));
  CHECK(!congested(100, 100, true)); // keyframes are always delivered

  CHECK(!evicted(7, 7));
  CHECK(evicted(8, 7));

  if (failures == 0)
    std::printf("PASS: video loss predicates\n");
  return failures ? 1 : 0;
}
