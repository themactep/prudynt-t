#ifndef FRAME_CLOCK_HPP
#define FRAME_CLOCK_HPP

#include <cstddef>
#include <cstdint>

// Presentation time of encoded video frames.
//
// One IMP_Encoder_GetStream call returns exactly one encoded frame on every
// platform, so frame() is called once per call with the timestamps of all of
// its packs.  The pack frameEnd flag is not consulted: the T23 libimp sets it
// on the SPS of a keyframe (SPS end=1, PPS end=0, IDR end=1).  Treating the
// SPS as a frame of its own gave the IDR the same timestamp, the "never go
// backwards" step below then moved it one frame interval later, and once the
// frame time was ahead of the encoder clock it never fell back: video ran one
// frame per GOP fast and drifted away from audio and wall time.
struct FrameClock {
  int64_t last_nonzero_us = 0;
  int64_t last_frame_us = 0;

  void reset() {
    last_nonzero_us = 0;
    last_frame_us = 0;
  }

  // packs: the packs of one call; each has an encoder .timestamp (0 = none).
  // Returns the time every pack of this frame is sent with; always > 0.
  template <typename Pack>
  int64_t frame(const Pack *packs, size_t pack_count, int64_t nominal_step_us) {
    int64_t frame_ts_us = 0;
    for (size_t j = 0; j < pack_count; ++j) {
      if (packs[j].timestamp > 0) {
        frame_ts_us = packs[j].timestamp;
      }
    }

    if (frame_ts_us > 0) {
      if (frame_ts_us > last_nonzero_us) {
        last_nonzero_us = frame_ts_us;
      } else {
        frame_ts_us = last_nonzero_us;
      }
    } else if (last_nonzero_us > 0) {
      frame_ts_us = last_nonzero_us;
    } else if (last_frame_us > 0) {
      frame_ts_us = last_frame_us + nominal_step_us;
    }

    // Guard against IMP encoder timestamp domain transitions
    // (relative->rebased) which cause large forward jumps.
    if (last_frame_us > 0 && frame_ts_us > last_frame_us) {
      int64_t fwd_step = frame_ts_us - last_frame_us;
      if (fwd_step > 2 * nominal_step_us) {
        frame_ts_us = last_frame_us + nominal_step_us;
        last_nonzero_us = frame_ts_us;
      }
    }

    if (last_frame_us > 0 && frame_ts_us <= last_frame_us) {
      frame_ts_us = last_frame_us + nominal_step_us;
    }
    if (frame_ts_us <= 0) {
      frame_ts_us = (last_frame_us > 0) ? (last_frame_us + nominal_step_us)
                                        : nominal_step_us;
    }

    for (size_t j = 0; j < pack_count; ++j) {
      if (packs[j].timestamp > last_nonzero_us) {
        last_nonzero_us = packs[j].timestamp;
      }
    }
    last_frame_us = frame_ts_us;
    return frame_ts_us;
  }
};

#endif
