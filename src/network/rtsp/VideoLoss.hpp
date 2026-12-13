#pragma once

#include <cstddef>
#include <cstdint>

namespace simple_rtsp {

// The ways a viewer loses video; each one shuts the keyframe gate.  They live
// here, apart from the drain loop, so the decisions can be tested without the
// IMP.
inline bool watermarked(size_t queued, size_t high, bool configOrSei) {
  return !configOrSei && queued > high;
}

inline bool congested(size_t depth, size_t capacity, bool keyframe) {
  return capacity > 0 && depth * 4 > capacity && !keyframe;
}

inline bool evicted(uint64_t seen, uint64_t last) {
  return seen != last;
}

} // namespace simple_rtsp
