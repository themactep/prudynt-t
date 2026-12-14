#ifndef GLOBALS_HPP
#define GLOBALS_HPP

#include "audio/IMPAudio.hpp"
#include "audio/IMPAudioOutput.hpp"
#include "audio/IMPBackchannel.hpp"
#include "video/IMPEncoder.hpp"
#include "video/IMPFramesource.hpp"
#include "video/OsdAccess.hpp"
#include "recording/MP4Recorder.hpp"
#include "stream/binary_semaphore.hpp"
#include "stream/MsgChannel.hpp"
#include "stream/nalu_pool.hpp"
#ifdef PREBUFFER_ENABLED
#include "recording/PreTriggerBuffer.hpp"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#define MSG_CHANNEL_SIZE 400
#define BACKCHANNEL_QUEUE_SIZE 200
#define AUDIO_OUTPUT_QUEUE_SIZE 64
#define NUM_AUDIO_CHANNELS 1
#define NUM_VIDEO_CHANNELS 2
#define NUM_JPEG_CHANNELS 2

using namespace std::chrono;

extern std::mutex
    mutex_main; // protects global_restart_rtsp and global_restart_video

struct AudioFrame {
  std::vector<uint8_t> data;
  struct timeval time;
};

struct H264NALUnit {
  // Shared NAL payload.  VideoWorker fills one pooled buffer per NAL and every
  // tap holds a reference (see pooledBuffer), so fan-out costs a refcount bump
  // instead of a copy per client.  The pool reclaims the storage when the last
  // reference is gone.
  std::shared_ptr<std::vector<uint8_t>> data;

  bool empty() const { return !data || data->empty(); }
  size_t size() const { return data ? data->size() : 0; }
  const uint8_t *bytes() const { return data ? data->data() : nullptr; }

  // Frame boundary tracking (detect incomplete frames)
  bool is_frame_start = false; // First NAL unit of frame
  bool is_frame_end = false;   // Last NAL unit of frame
  uint32_t frame_id = 0;       // Unique per video frame
  uint32_t packet_index = 0;   // Position within frame (0-based)
  uint32_t packet_count = 0;   // Total NAL units in frame

  struct timeval time{0, 0};
  // Encoder timestamp in microseconds (from IMP encoder, monotonic)
  int64_t imp_ts = 0;
  // True for IDR frames and parameter sets (SPS/PPS/VPS) --- safe to drop the
  // rest under congestion
  bool is_keyframe = false;
};

struct BackchannelFrame {
  std::vector<uint8_t> payload;
  IMPBackchannelFormat format;
  unsigned int clientSessionId;
  bool isShutdownSentinel{false};
};

struct VideoTapEntry {
  uint64_t id{0};
  std::weak_ptr<MsgChannel<H264NALUnit>> queue;
  std::function<void(void)> notify;
};

struct AudioTapEntry {
  uint64_t id{0};
  std::weak_ptr<MsgChannel<AudioFrame>> queue;
  std::function<void(void)> notify;
};

enum class AudioPlaybackJobType { PCM, CLEAR, STOP, WAIT, RECONFIGURE };

struct AudioPlaybackJob {
  AudioPlaybackJobType type{AudioPlaybackJobType::PCM};
  std::vector<int16_t> samples;
  /// Desired AO sample rate for RECONFIGURE jobs, or 0 to keep current.
  int sampleRate{0};
  bool hasVolume{false};
  int volume{0};
  bool hasGain{false};
  int gain{0};
  bool hasMute{false};
  bool mute{false};
  int wait_ms{0};
  bool flush_after_wait{false};
  int silence_ms{0};
  std::shared_ptr<std::promise<void>> completion;
};

struct jpeg_stream {
  int encChn;
  int streamChn;
  _stream *stream;
  std::atomic<bool> running; // set to false to make jpeg_grabber thread exit
  std::atomic<bool> active{false};
  bool encoder_paused = false; // encoder idled while no jpeg requests
  // Two-phase hot restart, as in video_stream.
  std::atomic<bool> hold_teardown{false};
  binary_semaphore_compat recv_stopped{0};
  binary_semaphore_compat teardown_go{0};
  pthread_t thread;
  IMPEncoder *imp_encoder;
  std::condition_variable should_grab_frames;
  binary_semaphore_compat is_activated{0};

  // In-memory snapshot buffer (JPEG bytes only), guarded by mutex_main when
  // updated
  std::vector<unsigned char> snapshot_buf;

  // Resolved base dimensions (from resolve_all_stream_geometry); a request
  // without w/h resets the encoder back to these after an explicit override.
  int base_width{0};
  int base_height{0};

  // Dynamic reconfiguration requests (applied by JPEGWorker)
  // Sequential frame counter for TRACE diagnostics (32-bit to avoid 64-bit
  // atomics)
  std::atomic<uint32_t> frame_seq{0};
  std::atomic<int> req_width{-1};
  std::atomic<int> req_height{-1};
  std::atomic<int> req_fps{-1};
  std::atomic<int> req_quality{-1}; // 1..100, -1 = none
  std::atomic<bool> reconfig{false};

  steady_clock::time_point last_image;
  steady_clock::time_point last_subscriber;

  void request() {
    auto now = steady_clock::now();
    {
      std::unique_lock lck(mutex_main);
      last_subscriber = now;
    }
    // Wake JPEG worker if it's sleeping
    should_grab_frames.notify_one();
  }

  bool request_or_overrun() {
    return duration_cast<milliseconds>(steady_clock::now() - last_subscriber)
               .count() < 1000;
  }

  jpeg_stream(int encChn, _stream *stream)
      : encChn(encChn), streamChn(stream ? stream->jpeg_channel : 0),
        stream(stream), running(false), imp_encoder(nullptr) {
  }
};

struct audio_stream {
  int devId;
  int aiChn;
  int aeChn;
  bool running;
  bool active{false};
  pthread_t thread;
  IMPAudio *imp_audio;
  std::function<void(void)> onDataCallback;
  /* Check whether onDataCallback is not null in a data race free manner.
   * Use only for optimizations, i.e., to skip work if no data callback
   * is registered right now.
   */
  std::atomic<bool> hasDataCallback;
  // Attached consumers (RTSP players + HTTP clients). hasDataCallback stays
  // true while this is above zero, so one client leaving does not idle the
  // worker while another is still attached.
  std::atomic<int> consumers{0};
  std::mutex onDataCallbackLock; // protects onDataCallback from deallocation
  std::condition_variable should_grab_frames;
  binary_semaphore_compat is_activated{0};

  std::mutex tap_mutex;
  std::vector<AudioTapEntry> audio_taps;

  audio_stream(int devId, int aiChn, int aeChn)
      : devId(devId), aiChn(aiChn), aeChn(aeChn), running(false),
        imp_audio(nullptr), onDataCallback{nullptr},
        hasDataCallback{false} {
  }
};

struct video_stream {
  int encChn;
  _stream *stream;
  const char *name;
  bool running;
  pthread_t thread;
  bool idr;
  int idr_fix;
  bool active{false};
  IMPEncoder *imp_encoder;
  IMPFramesource *imp_framesource;
  // Guards imp_encoder for threads other than the video worker (OsdAccess.hpp).
  std::mutex osd_mutex;
  std::shared_ptr<NaluPool> nalu_pool;
  std::function<void(void)> onDataCallback;
  bool run_for_jpeg; // see comment in audio_stream
  bool encoder_paused = false; // encoder idled while no subscribers
  // Two-phase hot restart: with hold_teardown set, the worker posts
  // recv_stopped once its encoder takes no more pictures and waits for
  // teardown_go before destroying anything.
  std::atomic<bool> hold_teardown{false};
  binary_semaphore_compat recv_stopped{0};
  binary_semaphore_compat teardown_go{0};
  std::atomic<bool> bootstrap_requested{false};
  std::atomic<bool> hasDataCallback; // see comment in audio_stream
  std::atomic<int> consumers{0};
  std::atomic<bool> mp4_waiting_for_idr;
  std::atomic<int64_t> mp4_required_idr_ts_us;
  std::atomic<int64_t> mp4_last_idr_ts_us;
  std::atomic<uint64_t> mp4_last_idr_request_ms;
  std::atomic<int64_t>
      mp4_prebuffer_offset_ms; // Offset for live frames when prebuffer is used
  std::atomic<bool>
      mp4_prebuffer_flushing; // True while prebuffer frames are being written
  std::mutex onDataCallbackLock; // protects onDataCallback from deallocation
  std::condition_variable should_grab_frames;
  binary_semaphore_compat is_activated{0};
  std::mutex codec_config_mutex;
  std::vector<uint8_t> latest_vps;
  std::vector<uint8_t> latest_sps;
  std::vector<uint8_t> latest_pps;
  bool have_vps;
  bool have_sps;
  bool have_pps;
  std::mutex tap_mutex;
  std::vector<VideoTapEntry> video_taps;
  std::atomic<bool> privacy_requested{false};
  // Prebuilt Annex-B black access unit (SPS + PPS + CAVLC twin PPS + all-I_PCM
  // black IDR). Injected while privacy is active so the real scene is never
  // transmitted; privacy_black_sent resets per client set.
  std::vector<uint8_t> privacy_black_au;
  std::atomic<bool> privacy_black_sent{false};
  int privacy_osd_handle{-1};  // OSD cover region handle for privacy

#ifdef PREBUFFER_ENABLED
  // Pre-trigger buffer for MP4 recording
  std::unique_ptr<PreTriggerBuffer> prebuffer;
#endif

  video_stream(int encChn, _stream *stream, const char *name)
      : encChn(encChn), stream(stream), name(name), running(false), idr(false),
        idr_fix(0), imp_encoder(nullptr), imp_framesource(nullptr),
        // 1 MiB per channel: the working set is now bounded by the per-client
        // tap byte caps, and every pooled byte is pinned for the life of the
        // process (the 4 MiB default meant up to 8 MiB on two channels).
        nalu_pool(std::make_shared<NaluPool>(32, 1024 * 1024)),
        onDataCallback(nullptr), run_for_jpeg{false}, hasDataCallback{false},
        mp4_waiting_for_idr{false}, mp4_required_idr_ts_us{-1},
        mp4_last_idr_ts_us{-1}, mp4_last_idr_request_ms{0},
        mp4_prebuffer_offset_ms{0}, mp4_prebuffer_flushing{false},
        have_vps(false), have_sps(false), have_pps(false) {
  }
};

struct backchannel_stream {
  std::shared_ptr<MsgChannel<BackchannelFrame>> inputQueue;
  IMPBackchannel *imp_backchannel;
  bool running;
  pthread_t thread;
  std::mutex mutex;
  std::condition_variable should_grab_frames;
  std::atomic<unsigned int> is_sending{0};

  backchannel_stream()
      : inputQueue(std::make_shared<MsgChannel<BackchannelFrame>>(
            BACKCHANNEL_QUEUE_SIZE)),
        imp_backchannel(nullptr), running(false) {
  }
};

struct audio_output_stream {
  std::shared_ptr<MsgChannel<AudioPlaybackJob>> jobQueue;
  std::atomic<bool> running{false};
  pthread_t thread;
  std::unique_ptr<class IMPAudioOutput> imp_audio_output;
  std::mutex control_mutex;
  int current_volume{0};
  int current_gain{0};
  bool current_mute{false};
  /// Actual hardware sample rate after IMP_AO_GetPubAttr. May differ from
  /// the configured output_sample_rate on platforms where the CODEC clock
  /// is shared between AI and AO (T10/T20/T21).
  std::atomic<int> hardwareSampleRate{0};

  audio_output_stream()
      : jobQueue(std::make_shared<MsgChannel<AudioPlaybackJob>>(
            AUDIO_OUTPUT_QUEUE_SIZE)) {
  }
};

extern std::condition_variable global_cv_worker_restart;

extern bool global_restart;
extern bool global_restart_rtsp;
extern bool global_restart_video;
extern bool global_restart_audio;

extern bool global_osd_thread_signal;
extern bool global_reload_osd;
extern bool global_main_thread_signal;
extern std::atomic<bool> global_motion_thread_signal;
extern std::atomic<char> global_rtsp_thread_signal;
extern std::atomic<int> global_rtsp_clients;

extern std::shared_ptr<jpeg_stream> global_jpeg[NUM_JPEG_CHANNELS];
extern std::shared_ptr<audio_stream> global_audio[NUM_AUDIO_CHANNELS];
extern std::shared_ptr<video_stream> global_video[NUM_VIDEO_CHANNELS];
extern std::shared_ptr<backchannel_stream> global_backchannel;
extern std::shared_ptr<audio_output_stream> global_audio_output;

extern std::array<MP4Recorder, NUM_VIDEO_CHANNELS> global_mp4_recorders;
extern std::atomic<int> global_mp4_active_recorders;
extern std::atomic<bool> global_shutdown_requested;

/* DayNightHistory moved to daynightd --- photosensing delegated.
 * See /run/thingino/daynight_history for ring buffer data. */

// When true, video workers should keep polling/grabbing frames even if
// there is no RTSP/WS client attached. This is used by the MP4 recorder
// so that a START command over the control FIFO does not require an
// external streaming client.
extern std::atomic<bool> global_force_video_active;

// True while RTSP advertises the mic stream. The RTSP thread sets it when it
// registers the audio track and clears it when it drops its registrations.
// A mic enabled while it is false has no track to reach new sessions.
extern std::atomic<bool> global_rtsp_audio_registered;

// hasDataCallback must mean "at least one consumer is attached", not "the last
// consumer that happened to leave". RTSP players and HTTP fMP4/MJPEG clients
// add and remove themselves here, so one client detaching does not idle the
// encoder while another is still watching.
inline void video_consumer_add(int chn) {
  if (chn < 0 || chn >= NUM_VIDEO_CHANNELS || !global_video[chn])
    return;
  auto &vs = global_video[chn];
  if (vs->consumers.fetch_add(1) == 0)
    vs->hasDataCallback.store(true, std::memory_order_relaxed);
  vs->should_grab_frames.notify_one();
}

inline void video_consumer_remove(int chn) {
  if (chn < 0 || chn >= NUM_VIDEO_CHANNELS || !global_video[chn])
    return;
  auto &vs = global_video[chn];
  if (vs->consumers.fetch_sub(1) <= 1) {
    vs->consumers.store(0);
    vs->hasDataCallback.store(false, std::memory_order_relaxed);
  }
}

// OSD text for threads other than the video worker. Empty without an OSD.
inline std::string video_osd_sei_json(int chn) {
  if (chn < 0 || chn >= NUM_VIDEO_CHANNELS || !global_video[chn])
    return {};
  auto &vs = global_video[chn];
  return osd_read(vs->osd_mutex, vs->imp_encoder,
                  [](auto &osd) { return osd.getSEIJson(); });
}

inline std::string video_osd_plaintext(int chn) {
  if (chn < 0 || chn >= NUM_VIDEO_CHANNELS || !global_video[chn])
    return {};
  auto &vs = global_video[chn];
  return osd_read(vs->osd_mutex, vs->imp_encoder,
                  [](auto &osd) { return osd.getPlaintextInfo(); });
}

inline void audio_consumer_add() {
  if (!global_audio[0])
    return;
  auto &as = global_audio[0];
  if (as->consumers.fetch_add(1) == 0)
    as->hasDataCallback.store(true, std::memory_order_relaxed);
  as->should_grab_frames.notify_one();
}

inline void audio_consumer_remove() {
  if (!global_audio[0])
    return;
  auto &as = global_audio[0];
  if (as->consumers.fetch_sub(1) <= 1) {
    as->consumers.store(0);
    as->hasDataCallback.store(false, std::memory_order_relaxed);
  }
}

inline VideoTapEntry
register_video_tap(int encChn, std::shared_ptr<MsgChannel<H264NALUnit>> queue,
                   std::function<void(void)> notify = {}) {
  static std::atomic<uint64_t> video_tap_seq{0};
  VideoTapEntry entry;
  entry.id = ++video_tap_seq;
  entry.queue = queue;
  entry.notify = std::move(notify);
  if (encChn >= 0 && encChn < NUM_VIDEO_CHANNELS) {
    queue->setPool(global_video[encChn]->nalu_pool);
    std::lock_guard<std::mutex> lock(global_video[encChn]->tap_mutex);
    global_video[encChn]->video_taps.push_back(entry);
    // A new client must receive the black keyframe if privacy is active.
    global_video[encChn]->privacy_black_sent.store(false,
                                                    std::memory_order_release);
  }
  return entry;
}

inline void unregister_video_tap(int encChn, uint64_t tap_id) {
  if (encChn < 0 || encChn >= NUM_VIDEO_CHANNELS) {
    return;
  }
  std::lock_guard<std::mutex> lock(global_video[encChn]->tap_mutex);
  auto &taps = global_video[encChn]->video_taps;
  taps.erase(
      std::remove_if(taps.begin(), taps.end(),
                     [&](const VideoTapEntry &v) { return v.id == tap_id; }),
      taps.end());
}

inline AudioTapEntry
register_audio_tap(int encChn, std::shared_ptr<MsgChannel<AudioFrame>> queue,
                   std::function<void(void)> notify = {}) {
  static std::atomic<uint64_t> audio_tap_seq{0};
  AudioTapEntry entry;
  entry.id = ++audio_tap_seq;
  entry.queue = queue;
  entry.notify = std::move(notify);
  if (encChn >= 0 && encChn < NUM_AUDIO_CHANNELS) {
    std::lock_guard<std::mutex> lock(global_audio[encChn]->tap_mutex);
    global_audio[encChn]->audio_taps.push_back(entry);
  }
  return entry;
}

inline void unregister_audio_tap(int encChn, uint64_t tap_id) {
  if (encChn < 0 || encChn >= NUM_AUDIO_CHANNELS) {
    return;
  }
  std::lock_guard<std::mutex> lock(global_audio[encChn]->tap_mutex);
  auto &taps = global_audio[encChn]->audio_taps;
  taps.erase(
      std::remove_if(taps.begin(), taps.end(),
                     [&](const AudioTapEntry &v) { return v.id == tap_id; }),
      taps.end());
}

#endif // GLOBALS_HPP
