// Host test for video/OsdAccess.hpp: a reader on another thread never uses an
// OSD after the video worker has retired its encoder.
// Build and run:
//   c++ -std=c++20 -Wall -Wextra -Werror -Isrc tests/test_osd_access.cpp -pthread -o /tmp/t
//   /tmp/t

#include "video/OsdAccess.hpp"

#include <atomic>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

int failures = 0;

void check(bool cond, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL: tests/test_osd_access.cpp:%d\n", line);
    ++failures;
  }
}

#define CHECK(cond) check((cond), __LINE__)

// Stand-ins for OSD and IMPEncoder. Retired objects are marked dead instead
// of freed, so a late reader shows up as a dead read, not as a crash that
// depends on the allocator.
std::atomic<int> dead_reads{0};

struct FakeOsd {
  std::atomic<bool> alive{true};
  std::string text{"{\"v\":1}"};

  std::string getSEIJson() {
    if (!alive)
      ++dead_reads;
    // Stay inside the call for a while, as the real one formats the elements,
    // so a retire has time to land in the middle.
    for (int i = 0; i < 50; ++i)
      std::this_thread::yield();
    if (!alive)
      ++dead_reads;
    return text;
  }
};

struct FakeEncoder {
  FakeOsd *osd{nullptr};
};

std::string sei(FakeOsd &osd) { return osd.getSEIJson(); }

void test_basics() {
  std::mutex m;
  FakeEncoder *slot = nullptr;

  CHECK(osd_read(m, slot, sei).empty()); // no encoder

  FakeEncoder no_osd;
  osd_publish(m, slot, &no_osd);
  CHECK(osd_read(m, slot, sei).empty()); // encoder without an OSD

  FakeOsd osd;
  FakeEncoder enc{&osd};
  osd_publish(m, slot, &enc);
  CHECK(slot == &enc);
  CHECK(osd_read(m, slot, sei) == osd.text);

  CHECK(osd_retire(m, slot) == &enc);
  CHECK(slot == nullptr);
  CHECK(osd_read(m, slot, sei).empty());
  CHECK(osd_retire(m, slot) == nullptr); // retiring twice is harmless
}

// The worker restarts the stream over and over while readers poll, the way
// RTSP subtitles and /api/v1/osd-sei do during a video restart.
void test_restart_under_readers() {
  const int restarts = 2000;
  const int readers = 3;

  std::mutex m;
  FakeEncoder *slot = nullptr;
  std::deque<FakeOsd> osds;
  std::deque<FakeEncoder> encoders;
  std::atomic<bool> done{false};
  std::atomic<int> reads{0};

  std::vector<std::thread> pool;
  for (int r = 0; r < readers; ++r)
    pool.emplace_back([&] {
      while (!done) {
        if (!osd_read(m, slot, sei).empty())
          ++reads;
      }
    });

  auto start = [&] {
    FakeOsd &osd = osds.emplace_back();
    FakeEncoder &enc = encoders.emplace_back(FakeEncoder{&osd});
    osd_publish(m, slot, &enc);
    return &enc;
  };
  auto stop = [&](FakeEncoder *enc) {
    CHECK(osd_retire(m, slot) == enc);
    enc->osd->alive = false; // deinit(): the OSD is gone from here on
  };

  // Restart only once the readers are reading, so they overlap every time.
  FakeEncoder *enc = start();
  while (reads == 0)
    std::this_thread::yield();
  for (int i = 0; i < restarts; ++i) {
    stop(enc);
    enc = start();
    std::this_thread::yield();
  }
  stop(enc);

  done = true;
  for (auto &t : pool)
    t.join();

  CHECK(dead_reads == 0);
  std::printf("osd access: %d restarts, %d reads, %d dead reads\n", restarts,
              reads.load(), dead_reads.load());
}

} // namespace

int main() {
  test_basics();
  test_restart_under_readers();
  if (failures) {
    std::fprintf(stderr, "test_osd_access: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("PASS: OSD readers never see a retired encoder\n");
  return 0;
}
