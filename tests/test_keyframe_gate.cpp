// Host test for KeyframeGate: after a viewer misses any video, nothing that
// depends on it may be sent until the next keyframe.
// Build and run:
//   c++ -std=c++20 -Wall -Wextra -Werror -Isrc tests/test_keyframe_gate.cpp
//       src/video/BlackFrame.cpp -o /tmp/test_keyframe_gate
//   /tmp/test_keyframe_gate

#include "network/rtsp/KeyframeGate.hpp"
#include "video/BlackFrame.hpp"

#include <cstdio>
#include <random>
#include <vector>

using simple_rtsp::KeyframeGate;
using Nal = std::vector<uint8_t>;

namespace {

int failures = 0;

void check(bool cond, int line, const char *what) {
  if (!cond) {
    std::fprintf(stderr, "FAIL: tests/test_keyframe_gate.cpp:%d %s\n", line,
                 what);
    ++failures;
  }
}

#define CHECK(cond) check((cond), __LINE__, #cond)

bool admit(KeyframeGate &g, const Nal &n, bool h265 = false) {
  return g.admit(n.data(), n.size(), h265);
}

// H.264 NAL units.  The top bit after a slice's NAL header is set when it is
// the first slice of its picture (first_mb_in_slice = 0).
const Nal kSps{0x67, 0x64, 0x00, 0x1e};
const Nal kPps{0x68, 0xef, 0x0f, 0x2c};
const Nal kSei{0x06, 0x05, 0xff};
const Nal kIdr{0x65, 0x88, 0x84};
const Nal kIdrFirst{0x65, 0x88, 0x01}; // first slice, different byte 2
const Nal kIdrLater{0x65, 0x01, 0x22}; // a later slice of an IDR picture
const Nal kInter{0x41, 0x9a, 0x26};

void gapUntilIdr() {
  KeyframeGate g;
  CHECK(g.waiting()); // a new viewer starts shut
  CHECK(!admit(g, kInter));
  CHECK(admit(g, kIdr));
  CHECK(admit(g, kInter));
  g.gap();
  CHECK(!admit(g, kInter));
  CHECK(!admit(g, kIdrLater)); // its first slice was lost
  CHECK(admit(g, kIdr));
  CHECK(admit(g, kIdrLater));
  CHECK(admit(g, kInter));
  g.gap();
  CHECK(!admit(g, kInter));
  CHECK(admit(g, kIdrFirst));
}

// Parameter sets and SEI pass, but they are not the keyframe: if the IDR
// behind them is lost, the gate must stay shut.
void parameterSetsDoNotOpen() {
  KeyframeGate g;
  for (const Nal *n : {&kSps, &kPps, &kSei}) {
    CHECK(admit(g, *n));
    CHECK(g.waiting());
  }
  CHECK(!admit(g, kInter));
  const uint8_t idr = 0x65; // a header with no slice behind it
  CHECK(!g.admit(&idr, 1, false));
  CHECK(g.waiting());
}

void h265() {
  const auto nal = [](int type, uint8_t slice) {
    return Nal{static_cast<uint8_t>(type << 1), 0x01, slice};
  };
  for (int type = 0; type < 64; ++type) {
    KeyframeGate g;
    const bool irap = type == 19 || type == 20;
    CHECK(admit(g, nal(type, 0x80), true) == (irap || type >= 32));
    CHECK(g.waiting() == !irap);
  }
  KeyframeGate g;
  CHECK(!admit(g, nal(19, 0x00), true));    // not the picture's first slice
  const uint8_t header[] = {19 << 1, 0x01}; // no slice header behind it
  CHECK(!g.admit(header, sizeof(header), true));
  CHECK(admit(g, nal(19, 0x80), true));
  CHECK(admit(g, nal(1, 0x80), true));
}

// Privacy mode sends a synthetic keyframe.  If the gate did not take it, a
// viewer would be left on the last real picture.
void privacyCoverOpens() {
  const Nal sps{0x67, 0x64, 0x00, 0x1e, 0xac, 0xb4, 0x05, 0x01, 0x7f,
                0xcb, 0x80, 0x88, 0x00, 0x00, 0x03, 0x00, 0x08, 0x00,
                0x00, 0x03, 0x01, 0x90, 0x78, 0xb1, 0x75};
  const Nal pps{0x68, 0xef, 0x0f, 0x2c, 0x8b};
  const Nal au = blackframe::buildBlackAccessUnit(sps, pps);
  std::vector<Nal> nals;
  size_t start = 4;
  for (size_t p = 4; p + 4 <= au.size(); ++p)
    if (au[p] == 0 && au[p + 1] == 0 && au[p + 2] == 0 && au[p + 3] == 1) {
      nals.emplace_back(au.begin() + start, au.begin() + p);
      start = p + 4;
      p += 3;
    }
  if (start < au.size())
    nals.emplace_back(au.begin() + start, au.end());
  CHECK(nals.size() == 4); // SPS, PPS, twin PPS, IDR
  // VideoWorker injects only the twin PPS and the IDR.
  KeyframeGate g;
  CHECK(admit(g, nals[2]));
  CHECK(admit(g, nals[3]));
  CHECK(!g.waiting());
}

// Random loss: every picture that is sent must have all of its predecessors
// back to a keyframe sent too, and a keyframe that arrives whole is sent.
void randomLoss() {
  const int before = failures;
  for (unsigned seed = 1; seed <= 100 && failures == before; ++seed) {
    std::mt19937 rng(seed);
    const int gop = 2 + static_cast<int>(rng() % 40);
    const unsigned lossPercent = 1 + rng() % 60;
    KeyframeGate g;
    bool intact = false; // the viewer holds an unbroken chain of pictures
    for (int picture = 0; picture < 2000 && failures == before; ++picture) {
      std::vector<const Nal *> unit = {&kInter};
      if (picture % gop == 0)
        unit = {&kSps, &kPps, &kSei, &kIdr};
      for (const Nal *n : unit) {
        if (rng() % 100 < lossPercent) {
          g.gap();
          intact = intact && n != &kIdr && n != &kInter;
          continue;
        }
        const bool sent = admit(g, *n);
        if (n == &kIdr)
          intact = true;
        CHECK(sent == (n == &kInter ? intact : true));
      }
    }
  }
}

} // namespace

int main() {
  gapUntilIdr();
  parameterSetsDoNotOpen();
  h265();
  privacyCoverOpens();
  randomLoss();
  if (failures) {
    std::fprintf(stderr, "%d check(s) failed\n", failures);
    return 1;
  }
  std::puts("PASS: nothing after a gap is sent before the next keyframe");
  return 0;
}
