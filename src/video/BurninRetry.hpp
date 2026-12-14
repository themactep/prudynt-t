#ifndef BurninRetry_hpp
#define BurninRetry_hpp

#include <algorithm>

// Retry pacing for the burned-in timestamp region. It lives apart from
// OSD.cpp so the schedule can be tested without the IMP.
//
// The OSD thread offers one attempt per tick (about once a second while
// burn-in is on). After a failed attempt the next one waits 1, 2, 4 ... ticks,
// capped at kMaxDelay, so a region that never registers costs one try a
// minute instead of a create/destroy pair every second. Failures are logged
// until the delay reaches the cap, then once every kLogEvery failures (about
// hourly), so a lasting failure stays visible without flooding the log.
class BurninRetry {
public:
  static constexpr unsigned kMaxDelay = 60;
  static constexpr unsigned kLogEvery = 60;

  // True when an attempt may run on this tick. Call once per tick.
  bool due() {
    if (wait_ == 0)
      return true;
    --wait_;
    return false;
  }

  // Records a failed attempt. Returns true when it should be logged.
  bool failed() {
    ++failures_;
    if (delay_ == kMaxDelay)
      ++capped_;
    delay_ = delay_ == 0 ? 1 : std::min(delay_ * 2, kMaxDelay);
    wait_ = delay_ - 1;
    return capped_ % kLogEvery == 0;
  }

  // Back to a fresh state: the next tick attempts at once.
  void reset() {
    failures_ = 0;
    capped_ = 0;
    delay_ = 0;
    wait_ = 0;
  }

  unsigned failures() const {
    return failures_;
  }
  unsigned delay() const {
    return delay_;
  }

private:
  unsigned failures_{0}; // failed attempts since the last reset
  unsigned capped_{0};   // failures made while the delay was already capped
  unsigned delay_{0};    // ticks from the last failure to the next attempt
  unsigned wait_{0};     // ticks still to skip
};

#endif
