#pragma once

#include <cstddef>
#include <cstdint>

namespace simple_rtsp {

// Inter pictures only decode on top of the pictures before them.  Once a
// viewer has missed any video, the next one that can be shown is a keyframe:
// sending the following inter pictures instead smears the image until then.
//
// Call gap() wherever video is lost, and pass every NAL unit to admit().
class KeyframeGate {
public:
  // Video was lost for this viewer, or it has not had any yet.
  void gap() {
    waiting_ = true;
  }
  bool waiting() const {
    return waiting_;
  }

  // Whether to send this NAL unit (without a start code).  While waiting,
  // parameter sets and SEI still pass; picture data does not until a
  // keyframe starts.
  bool admit(const uint8_t *nal, size_t len, bool h265) {
    if (!waiting_ || !isPicture(nal, len, h265))
      return true;
    if (!startsKeyframe(nal, len, h265))
      return false;
    waiting_ = false;
    return true;
  }

private:
  static bool isPicture(const uint8_t *nal, size_t len, bool h265) {
    if (h265)
      return len >= 2 && ((nal[0] >> 1) & 0x3F) < 32; // VCL types
    if (len < 1)
      return false;
    // 1 is a non-IDR slice, 2..4 its data partitions, 5 an IDR slice.  An
    // IDR is never partitioned: it always uses type 5, so startsKeyframe()
    // only has to look at 5.
    const uint8_t type = nal[0] & 0x1F;
    return type >= 1 && type <= 5;
  }

  // The first slice of a picture that needs nothing before it.  The first
  // bit of the slice header says "first slice": first_mb_in_slice == 0 in
  // H.264 (coded as a single 1 bit), first_slice_segment_in_pic_flag in
  // H.265.
  static bool startsKeyframe(const uint8_t *nal, size_t len, bool h265) {
    if (h265) {
      if (len < 3)
        return false;
      const uint8_t type = (nal[0] >> 1) & 0x3F;
      // IDR 19/20 only.  BLA 16..18 and CRA 21 have leading pictures that
      // reference pictures before them, so a gated viewer that missed video
      // cannot decode them; 22/23 are reserved IRAP.
      return (type == 19 || type == 20) && (nal[2] & 0x80); // IDR
    }
    return len >= 2 && (nal[0] & 0x1F) == 5 && (nal[1] & 0x80); // IDR
  }

  bool waiting_ = true;
};

} // namespace simple_rtsp
