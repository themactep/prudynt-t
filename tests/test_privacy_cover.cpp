// Host test for the privacy cover's ownership (thingino issue #2225): a
// channel owns at most one OSD cover region, so a repeated "on" must not
// create a second one that "off" can never remove.
// Build and run:
//   c++ -std=c++20 -Wall -Wextra -Werror -Itests/privacy_stubs -Isrc
//       tests/test_privacy_cover.cpp src/video/BlackFrame.cpp -o /tmp/t
//   /tmp/t
// The stubs in tests/privacy_stubs stand in for the IMP SDK, the logger and
// the stream globals; the OSD fake draws every registered, shown region.

#include "video/VideoPrivacyControl.cpp"

#include <cstdio>

namespace {

int failures = 0;

void check(bool cond, int line, const char *what) {
  if (!cond) {
    std::fprintf(stderr, "FAIL: tests/test_privacy_cover.cpp:%d %s\n", line,
                 what);
    ++failures;
  }
}

#define CHECK(cond) check((cond), __LINE__, #cond)

const std::vector<uint8_t> kSps{0x67, 0x64, 0x00, 0x1e, 0xac, 0xb4, 0x05,
                                0x01, 0x7f, 0xcb, 0x80, 0x88, 0x00, 0x00,
                                0x03, 0x00, 0x08, 0x00, 0x00, 0x03, 0x01,
                                0x90, 0x78, 0xb1, 0x75};
const std::vector<uint8_t> kPps{0x68, 0xef, 0x0f, 0x2c, 0x8b};

void setUp() {
  fake_osd::reset();
  cfg = std::make_shared<FakeCfg>();
  _stream *streams[NUM_VIDEO_CHANNELS] = {&cfg->stream0, &cfg->stream1};
  for (int ch = 0; ch < NUM_VIDEO_CHANNELS; ++ch) {
    global_video[ch] = std::make_shared<video_stream>(ch, streams[ch]);
    global_video[ch]->latest_sps = kSps;
    global_video[ch]->latest_pps = kPps;
  }
}

bool coveredOnce() {
  for (int ch = 0; ch < NUM_VIDEO_CHANNELS; ++ch) {
    if (fake_osd::shown_on(ch) != 1)
      return false;
    if (!global_video[ch]->privacy_requested.load())
      return false;
  }
  return true;
}

bool clear() {
  for (int ch = 0; ch < NUM_VIDEO_CHANNELS; ++ch) {
    if (fake_osd::shown_on(ch) != 0)
      return false;
    if (global_video[ch]->privacy_requested.load())
      return false;
    if (global_video[ch]->privacy_osd_handle != -1)
      return false;
  }
  return fake_osd::created.empty() && fake_osd::registered.empty();
}

// One on/off cycle: the case that already worked on cameras.
void onOff() {
  setUp();
  handleCommand("PRIVACY value=on");
  CHECK(coveredOnce());
  handleCommand("PRIVACY value=off");
  CHECK(clear());
}

// The issue's reproduction: on, on, off must leave a live picture.
void onOnOff() {
  setUp();
  handleCommand("PRIVACY value=on");
  CHECK(coveredOnce());
  handleCommand("PRIVACY value=on");
  CHECK(coveredOnce());
  handleCommand("PRIVACY value=off");
  CHECK(clear());
  // Before the fix the first cover stayed registered and shown here.
  CHECK(fake_osd::shown_on(0) == 0);
  CHECK(fake_osd::shown_on(1) == 0);
}

// A repeated "on" must not rebuild the cover keyframe: the video worker is
// reading privacy_black_au while privacy is active.
void repeatedOnKeepsKeyframe() {
  setUp();
  handleCommand("PRIVACY value=on");
  const uint8_t *au = global_video[0]->privacy_black_au.data();
  const size_t len = global_video[0]->privacy_black_au.size();
  CHECK(au != nullptr && len > 0);
  handleCommand("PRIVACY value=on");
  CHECK(global_video[0]->privacy_black_au.data() == au);
  CHECK(global_video[0]->privacy_black_au.size() == len);
  handleCommand("PRIVACY value=off");
  CHECK(clear());
}

// Every spelling of the command reaches the same all-channel path: the web
// API's "channel=all value=1", the shell's "on", and a per-channel "ch=0",
// whose channel key is ignored. Mixing them must still give one cover per
// channel, and one "off" takes every cover down.
void mixedSpellings() {
  setUp();
  handleCommand("PRIVACY ch=0 value=on");
  CHECK(coveredOnce());
  handleCommand("PRIVACY channel=all value=1");
  CHECK(coveredOnce());
  handleCommand("privacy on");
  CHECK(coveredOnce());
  handleCommand("PRIVACY ch=1 value=off");
  CHECK(clear());
  handleCommand("PRIVACY channel=all value=0"); // off while off
  CHECK(clear());
}

// Cycles after the repeat still work, and nothing accumulates.
void cycles() {
  setUp();
  for (int i = 0; i < 5; ++i) {
    handleCommand("PRIVACY value=on");
    handleCommand("PRIVACY value=on");
    CHECK(coveredOnce());
    CHECK(fake_osd::created.size() == NUM_VIDEO_CHANNELS);
    handleCommand("PRIVACY value=off");
    CHECK(clear());
  }
}

} // namespace

int main() {
  privacy_test::verbose = std::getenv("PRIVACY_TEST_VERBOSE") != nullptr;
  onOff();
  onOnOff();
  repeatedOnKeepsKeyframe();
  mixedSpellings();
  cycles();
  if (failures) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  std::puts("PASS: a repeated privacy on keeps one cover per channel");
  return 0;
}
