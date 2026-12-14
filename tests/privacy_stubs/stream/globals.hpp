// Host stand-in for stream/globals.hpp, for tests/test_privacy_cover.cpp only:
// just the fields VideoPrivacyControl.cpp touches.
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#define NUM_VIDEO_CHANNELS 2

struct _stream {
  const char *format;
  int width;
  int height;
  bool enabled;
};

struct H264NALUnit {};

struct FakeTapQueue {
  bool read(H264NALUnit *) { return false; }
  void noteDropped(size_t) {}
};

struct VideoTapEntry {
  std::weak_ptr<FakeTapQueue> queue;
};

struct video_stream {
  int encChn;
  _stream *stream;
  bool running{true};
  std::atomic<bool> bootstrap_requested{false};
  std::condition_variable should_grab_frames;
  std::mutex codec_config_mutex;
  std::vector<uint8_t> latest_sps;
  std::vector<uint8_t> latest_pps;
  bool have_sps{true};
  bool have_pps{true};
  std::mutex tap_mutex;
  std::vector<VideoTapEntry> video_taps;
  std::atomic<bool> privacy_requested{false};
  std::vector<uint8_t> privacy_black_au;
  std::atomic<bool> privacy_black_sent{false};
  int privacy_osd_handle{-1};

  video_stream(int chn, _stream *s) : encChn(chn), stream(s) {}
};

struct FakeCfg {
  struct {
    bool enabled{false};
    bool save_state{false};
  } privacy;
  _stream stream0{"H264", 1920, 1080, true};
  _stream stream1{"H264", 640, 360, true};
  template <typename T> bool set(const std::string &, T) { return true; }
  bool updateConfig() { return true; }
};

inline std::shared_ptr<video_stream> global_video[NUM_VIDEO_CHANNELS];
inline std::atomic<bool> global_shutdown_requested{false};
inline std::shared_ptr<FakeCfg> cfg;
