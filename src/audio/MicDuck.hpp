#ifndef MIC_DUCK_HPP
#define MIC_DUCK_HPP

// Mic ducking for talk-back echo: while the speaker plays, the mic hears it
// and the far end gets its own voice back. MicDuck tracks when audible
// speaker audio finishes playing so the mic path can mute until then plus a
// hold window for room reverb.
//
// IMP_AO_SendFrame returns once a frame is queued, not when it is heard, so
// the end of playback is tracked from queued sample counts, not send times.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

class MicDuck {
public:
  // Peak below this (about -40 dBFS) counts as silence and does not mute.
  static constexpr int kAudiblePeak = 328;

  static int64_t clock_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  }

  static bool audible(const int16_t *s, size_t n) {
    for (size_t i = 0; i < n; ++i) {
      if (std::abs(static_cast<int>(s[i])) > kAudiblePeak)
        return true;
    }
    return false;
  }

  // Speaker thread: n samples at rate Hz were queued at now_ms.
  void queued(int64_t now_ms, const int16_t *s, size_t n, int rate) {
    if (queue_end_ms_ < now_ms)
      queue_end_ms_ = now_ms;
    queue_end_ms_ += static_cast<int64_t>(n) * 1000 / (rate > 0 ? rate : 1);
    if (audible(s, n))
      audible_until_ms_.store(queue_end_ms_, std::memory_order_relaxed);
  }

  // Speaker thread: the output buffer was dropped, nothing is left to play.
  void flushed(int64_t now_ms) {
    queue_end_ms_ = now_ms;
    if (audible_until_ms_.load(std::memory_order_relaxed) > now_ms)
      audible_until_ms_.store(now_ms, std::memory_order_relaxed);
  }

  // Mic thread: true while audible speaker audio plays and for hold_ms after.
  bool muted(int64_t now_ms, int hold_ms) const {
    return now_ms < audible_until_ms_.load(std::memory_order_relaxed) + hold_ms;
  }

private:
  int64_t queue_end_ms_ = 0;
  std::atomic<int64_t> audible_until_ms_{INT64_MIN / 2};
};

// One instance: prudynt drives a single AO channel.
inline MicDuck g_mic_duck;

#endif // MIC_DUCK_HPP
