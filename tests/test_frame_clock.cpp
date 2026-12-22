// Host test for FrameClock: frame times must follow the encoder clock.
//
// The T23 libimp returns a keyframe as three packs in one
// IMP_Encoder_GetStream call: SPS (frameEnd=1), PPS (frameEnd=0), IDR
// (frameEnd=1), all with the same timestamp.  These tests feed FrameClock the
// pack timestamps a T23 produces and check the frame times it returns.
#include "video/FrameClock.hpp"

#include <cstdio>
#include <cstdlib>
#include <vector>

struct Pack {
  int64_t timestamp;
};

static int failures = 0;

#define CHECK(cond, ...)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::printf("FAIL %s:%d: ", __FILE__, __LINE__);                         \
      std::printf(__VA_ARGS__);                                                \
      std::printf("\n");                                                       \
      ++failures;                                                              \
    }                                                                          \
  } while (0)

static const int64_t kNominal = 40000; // 25 fps
static const int kGop = 75;

// One call per frame, as VideoWorker does.  The sensor runs at interval_us
// (slightly faster than nominal is the case that used to drift).
static void frame_per_call_tracks_encoder(int64_t interval_us) {
  FrameClock clock;
  const int frames = 25 * 3600 * 3; // three hours
  int64_t enc = 1000000;
  int64_t worst = 0;
  int64_t prev = 0;
  for (int n = 0; n < frames; ++n, enc += interval_us) {
    std::vector<Pack> packs;
    if (n % kGop == 0)
      packs = {{enc}, {enc}, {enc}}; // SPS, PPS, IDR
    else
      packs = {{enc}};
    int64_t t = clock.frame(packs.data(), packs.size(), kNominal);
    CHECK(t > prev, "frame %d: time %lld not after %lld", n, (long long)t,
          (long long)prev);
    int64_t off = t - enc;
    if (off < 0)
      off = -off;
    if (off > worst)
      worst = off;
    prev = t;
  }
  CHECK(worst == 0,
        "interval %lld us: frame time left the encoder clock by %lld us",
        (long long)interval_us, (long long)worst);
}

// What the old code did: the SPS ended a "frame" of its own, so the IDR got
// the same timestamp a second time.  Kept to show why one call must be one
// frame: with a sensor a hair faster than nominal the time runs away.
static void split_keyframe_drifts() {
  FrameClock clock;
  const int frames = 25 * 3600; // one hour
  int64_t enc = 1000000;
  int64_t t = 0;
  for (int n = 0; n < frames; ++n, enc += kNominal - 2) {
    Pack p{enc};
    if (n % kGop == 0)
      clock.frame(&p, 1, kNominal); // SPS as a frame
    t = clock.frame(&p, 1, kNominal);
  }
  int64_t lead = t - (enc - (kNominal - 2));
  CHECK(lead > 40 * kNominal,
        "split keyframes: expected the old drift (>1.6 s in an hour), got %lld "
        "us",
        (long long)lead);
}

// Packs without a timestamp: frame times still advance by the nominal step.
static void zero_timestamps_advance() {
  FrameClock clock;
  Pack p{0};
  int64_t prev = 0;
  for (int n = 0; n < 10; ++n) {
    int64_t t = clock.frame(&p, 1, kNominal);
    CHECK(t == prev + kNominal, "frame %d: %lld, expected %lld", n,
          (long long)t, (long long)(prev + kNominal));
    prev = t;
  }
}

// A forward jump in the encoder clock (domain change) must not jump the
// frame time.
static void forward_jump_is_absorbed() {
  FrameClock clock;
  Pack p{1000000};
  int64_t t0 = clock.frame(&p, 1, kNominal);
  p.timestamp += 3000000;
  int64_t t1 = clock.frame(&p, 1, kNominal);
  CHECK(t1 == t0 + kNominal, "jump: %lld after %lld", (long long)t1,
        (long long)t0);
}

// After reset() (first viewer connects) the clock follows the encoder again.
static void reset_resyncs() {
  FrameClock clock;
  Pack p{5000000};
  clock.frame(&p, 1, kNominal);
  clock.reset();
  p.timestamp = 1000000;
  CHECK(clock.frame(&p, 1, kNominal) == 1000000, "reset did not resync");
}

int main() {
  frame_per_call_tracks_encoder(kNominal - 2); // sensor slightly fast
  frame_per_call_tracks_encoder(kNominal);
  frame_per_call_tracks_encoder(kNominal + 2); // sensor slightly slow
  split_keyframe_drifts();
  zero_timestamps_advance();
  forward_jump_is_absorbed();
  reset_resyncs();
  if (failures) {
    std::printf("test_frame_clock: %d failure(s)\n", failures);
    return EXIT_FAILURE;
  }
  std::printf(
      "PASS: frame times follow the encoder clock, one frame per call\n");
  return EXIT_SUCCESS;
}
