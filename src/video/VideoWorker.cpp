#include "video/VideoWorker.hpp"
#include "video/JPEGWorker.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <utility>

#include "config/Config.hpp"
#include "video/IMPEncoder.hpp"
#include "video/IMPFramesource.hpp"
#include "video/H264SpsRewrite.hpp"
#include "video/H265SpsRewrite.hpp"
#include "util/Logger.hpp"
#include "recording/PreTriggerBuffer.hpp"
#include "video/SEIWriter.hpp"
#include "util/WorkerUtils.hpp"
#include "stream/globals.hpp"

#undef MODULE
#define MODULE "VideoWorker"

namespace {

// H.264 level table: (level_idc, MaxFS, MaxMBPS).
// MaxFS = max frame size in macroblocks; MaxMBPS = max macroblock rate.
struct H264Level {
    int idc;
    long long maxFs;
    long long maxMbps;
};
static const H264Level kH264Levels[] = {
    {30, 1620, 40500},    {31, 3600, 108000},   {32, 5120, 216000},
    {40, 8192, 245760},   {41, 8192, 245760},   {42, 8704, 522240},
    {50, 22080, 589824},  {51, 36864, 983040},  {52, 36864, 2073600},
};

// Minimum level_idc (encoded as level*10) that fits a frame of `fsMbs` macroblocks
// at `fps`.  A too-low level makes a decoder sized by it allocate an undersized
// frame buffer, which overflows at a deterministic macroblock row and desyncs the
// bitstream ("Invalid level prefix" / "out of range intra chroma pred mode" /
// "error while decoding MB").
uint8_t h264LevelForFrameMbs(long long fsMbs, int fps) {
    long long mbps = fsMbs * (fps > 0 ? fps : 30);
    uint8_t chosen = 0x29; // 4.1 fallback
    for (const auto &lv : kH264Levels) {
        if (fsMbs <= lv.maxFs && mbps <= lv.maxMbps) {
            chosen = static_cast<uint8_t>(lv.idc);
            break;
        }
    }
    // 4.0 and 4.1 share MaxFS/MaxMBPS; prefer 4.1 (the value previously
    // pinned) for the common <=1080p case.
    if (chosen == 0x28) chosen = 0x29;
    return chosen;
}

// ---- Minimal H.264 SPS parser (enough to read the coded frame size) --------

struct BitReader {
    const uint8_t *p;
    size_t n;
    size_t byte;
    uint8_t mask;
    BitReader(const uint8_t *d, size_t l) : p(d), n(l), byte(0), mask(0x80) {}
    int getBit() {
        if (byte >= n) return 0;
        int b = (p[byte] & mask) ? 1 : 0;
        mask >>= 1;
        if (mask == 0) { mask = 0x80; ++byte; }
        return b;
    }
    uint32_t getBits(int cnt) {
        uint32_t v = 0;
        for (int i = 0; i < cnt; ++i) v = (v << 1) | getBit();
        return v;
    }
    uint32_t getUE() {
        int zeros = 0;
        while (getBit() == 0 && zeros < 32) ++zeros;
        if (zeros == 0) return 0;
        // H.264 9.1.1: codeNum = 2^zeros - 1 + read_bits(zeros). The leading
        // '1' is consumed by the loop above; read_bits(zeros) is the zeros
        // bits after it. The previous form shifted the (2^zeros - 1) base
        // left by zeros instead of adding, which corrupts every ue(v) >= 3
        // (e.g. pic_width_in_mbs_minus1 = 79 decoded as 4047).
        uint32_t low = 0;
        for (int i = 0; i < zeros; ++i) low = (low << 1) | getBit();
        return (1u << zeros) - 1 + low;
    }
    int getSE() {
        uint32_t k = getUE();
        return (k & 1) ? static_cast<int>((k + 1) >> 1) : -static_cast<int>(k >> 1);
    }
};

// Strip emulation-prevention bytes (00 00 03 -> 00 00) to recover the RBSP.
static std::vector<uint8_t> h264Rbsp(const uint8_t *data, size_t len) {
    std::vector<uint8_t> rbsp;
    rbsp.reserve(len);
    for (size_t i = 0; i < len; ++i) {
        if (i + 2 < len && data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 3) {
            rbsp.push_back(0);
            rbsp.push_back(0);
            i += 2; // skip the 0x03
            continue;
        }
        rbsp.push_back(data[i]);
    }
    return rbsp;
}

// Parse an SPS (including its NAL header byte) and return the coded frame size
// in macroblocks.  Returns 0 if the SPS can't be parsed.
long long h264SpsFrameMbs(const uint8_t *sps, size_t len) {
    if (len < 4) return 0;
    std::vector<uint8_t> rbsp = h264Rbsp(sps + 1, len - 1); // skip NAL header
    if (rbsp.size() < 3) return 0;

    BitReader br(rbsp.data(), rbsp.size());
    uint32_t profile = br.getBits(8);
    br.getBits(8); // constraint flags + reserved
    br.getBits(8); // level_idc
    br.getUE();    // seq_parameter_set_id

    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 ||
        profile == 44 || profile == 83 || profile == 86 || profile == 118 ||
        profile == 128 || profile == 138 || profile == 139 || profile == 134 ||
        profile == 135) {
        uint32_t chroma = br.getUE();
        if (chroma == 3) br.getBit(); // separate_colour_plane_flag
        br.getUE(); // bit_depth_luma_minus8
        br.getUE(); // bit_depth_chroma_minus8
        br.getBit(); // qpprime_y_zero_transform_bypass_flag
        if (br.getBit()) { // seq_scaling_matrix_present_flag
            int count = (chroma != 3) ? 8 : 12;
            for (int i = 0; i < count; ++i) {
                if (br.getBit()) { // scaling_list_present_flag
                    int size = (i < 6) ? 16 : 64;
                    int last = 8, next = 8;
                    for (int j = 0; j < size; ++j) {
                        if (next != 0) {
                            int delta = br.getSE();
                            next = (last + delta + 256) & 0xFF;
                        }
                        if (next != 0) last = next;
                    }
                }
            }
        }
    }

    br.getUE();              // log2_max_frame_num_minus4
    uint32_t poc = br.getUE();
    if (poc == 0) {
        br.getUE();          // log2_max_pic_order_cnt_lsb_minus4
    } else if (poc == 1) {
        br.getBit();         // delta_pic_order_always_zero_flag
        br.getSE();          // offset_for_non_ref_pic
        br.getSE();          // offset_for_top_to_bottom_field
        uint32_t n = br.getUE();
        for (uint32_t i = 0; i < n; ++i) br.getSE();
    }
    br.getUE();              // max_num_ref_frames
    br.getBit();             // gaps_in_frame_num_value_allowed_flag
    uint32_t wMbs = br.getUE() + 1;        // pic_width_in_mbs
    uint32_t hUnits = br.getUE() + 1;      // pic_height_in_map_units
    uint32_t fmo = br.getBit();            // frame_mbs_only_flag
    if (!fmo) br.getBit();                 // mb_adaptive_frame_field_flag
    uint32_t frameMbs = hUnits * (fmo ? 1u : 2u);
    return static_cast<long long>(wMbs) * frameMbs;
}

// Choose the level_idc for the real SPS dimensions, falling back to the
// configured resolution when the SPS can't be parsed.
uint8_t h264LevelForSps(const std::vector<uint8_t> &sps,
                        const std::shared_ptr<video_stream> &vs, int fps) {
    long long fs = h264SpsFrameMbs(sps.data(), sps.size());
    if (fs > 0) return h264LevelForFrameMbs(fs, fps);
    // Fallback: use configured resolution.
    if (vs && vs->stream && vs->stream->width > 0 && vs->stream->height > 0) {
        int wMbs = (vs->stream->width + 15) / 16;
        int hMbs = (vs->stream->height + 15) / 16;
        return h264LevelForFrameMbs(static_cast<long long>(wMbs) * hMbs, fps);
    }
    return 0x29;
}

int streamFps(const std::shared_ptr<video_stream> &vs) {
    if (vs && vs->stream) return vs->stream->fps;
    return 0;
}

} // namespace

VideoWorker::VideoWorker(int chn) : encChn(chn) {
  LOG_DEBUG("VideoWorker created for channel " << encChn);
}

VideoWorker::~VideoWorker() {
  LOG_DEBUG("VideoWorker destroyed for channel " << encChn);
}

void VideoWorker::run() {
  LOG_DEBUG("Start video processing run loop for stream " << encChn);

  auto &channel_recorder = global_mp4_recorders[encChn];
  auto monotonic_ms = []() -> uint64_t {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
  };
  constexpr uint64_t kIdrRequestIntervalMs = 250;
  // Each encoder force-cycle re-opens the capture device and its buffers are
  // not returned, so CreatePool() starts failing and the board runs out of
  // memory.  Cap the attempts instead of cycling forever.
  constexpr int kMaxEncoderRecoveryCycles = 5;

  uint32_t bps = 0;
  uint32_t fps = 0;
  int poll_timeout_streak = 0; // Encoder watchdog: consecutive timeouts
  uint64_t total_frames = 0; // frames produced since this loop started
  bool fs_fallback_done = false; // nrVBs=1 framesource fallback attempted
  int recovery_cycles = 0; // bounded force-cycles since the last good frame
  unsigned long long ms = 0;
  bool run_for_jpeg = false;
  auto video_state = global_video[encChn];
  std::vector<uint8_t> mp4_sample;
  std::vector<uint8_t> wrap_buf;        // persistent: avoid per-pack alloc
  std::vector<VideoTapEntry> taps_copy; // persistent: avoid per-NAL alloc
  bool mp4_sample_is_key = false;
  int64_t mp4_sample_ts_us = -1;
  int64_t mp4_sample_ts_base_us = -1;
  int64_t mp4_last_ts_us = 0;
  int64_t mp4_ts_offset_us = 0;
  bool mp4_waiting_frame_end = false;
  bool mp4_inserted_codec_config = false;

#ifdef PREBUFFER_ENABLED
  // Prebuffer frame accumulation (similar to mp4_sample)
  std::vector<uint8_t> prebuffer_sample;
  bool prebuffer_sample_is_key = false;
  int64_t prebuffer_sample_ts_us = -1;
#endif

#ifdef PREBUFFER_ENABLED
  // Queue for frames that arrive during prebuffer flush
  struct PendingFrame {
    std::vector<uint8_t> data;
    int64_t timestamp_us;
    bool is_keyframe;
  };
  std::vector<PendingFrame> pending_frames_during_flush;
  // Hard cap on queued frames. The queue is only used while
  // mp4_prebuffer_flushing is set; a full cap means the flush never
  // completed (recorder start failed or hung) -- drop oldest to protect RAM.
  static constexpr size_t kMaxPendingFramesDuringFlush = 32;
  auto enqueue_pending_frame = [&](PendingFrame &&pf) {
    if (pending_frames_during_flush.size() >=
        kMaxPendingFramesDuringFlush) {
      pending_frames_during_flush.erase(
          pending_frames_during_flush.begin());
    }
    pending_frames_during_flush.push_back(std::move(pf));
  };
#endif
  auto compute_frame_switch_threshold = [](int fps_value) -> int64_t {
    int fps = fps_value > 0 ? fps_value : 25;
    int64_t frame_period = 1000000LL / fps;
    return std::max<int64_t>(frame_period / 2, 2000LL);
  };
  int last_mp4_fps =
      (video_state && video_state->stream) ? video_state->stream->fps : 0;
  int64_t mp4_frame_switch_threshold_us =
      compute_frame_switch_threshold(last_mp4_fps);

  int64_t ts_last_nonzero_us = 0;
  int64_t ts_last_frame_us = 0;
  int64_t ts_last_rtp_us = 0;
  int64_t ts_current_frame_us = 0;
  bool ts_have_current_frame = false;
  bool had_video_clients = false;

  auto reset_mp4_sample = [&]() {
    mp4_sample.clear();
    mp4_sample_is_key = false;
    mp4_sample_ts_us = -1;
    mp4_waiting_frame_end = false;
    mp4_inserted_codec_config = false;
  };

#ifdef PREBUFFER_ENABLED
  auto reset_prebuffer_sample = [&]() {
    prebuffer_sample.clear();
    prebuffer_sample_is_key = false;
    prebuffer_sample_ts_us = -1;
  };

  auto flush_prebuffer_sample = [&]() {
    if (prebuffer_sample.empty() || !global_video[encChn]->prebuffer) {
      reset_prebuffer_sample();
      return;
    }

    global_video[encChn]->prebuffer->addFrame(
        prebuffer_sample.data(), prebuffer_sample.size(),
        prebuffer_sample_ts_us, prebuffer_sample_is_key);
    reset_prebuffer_sample();
  };
#endif

  auto reset_mp4_state = [&]() {
    reset_mp4_sample();
    mp4_sample_ts_base_us = -1;
    mp4_last_ts_us = 0;
    mp4_ts_offset_us = 0;
  };

  // Loop rotation reopens the recorder in the same tick as the previous
  // segment closes, so the inactive check below does not reliably observe the
  // gap. Track the recorder generation like AudioWorker and rebase the video
  // clock on every new segment instead of on observed inactivity.
  uint64_t mp4_recorder_generation = channel_recorder.generation();

  auto flush_mp4_sample = [&](bool recorder_active) {
    static bool was_recorder_active = false;

    if (!recorder_active) {
      if (was_recorder_active) {
#ifdef PREBUFFER_ENABLED
        pending_frames_during_flush.clear(); // Clear pending frames
#endif
      }
      was_recorder_active = false;
      reset_mp4_sample();
      return;
    }
    was_recorder_active = true;

    if (mp4_sample.empty()) {
      reset_mp4_sample();
      return;
    }

#ifdef PREBUFFER_ENABLED
    // Queue frames while prebuffer is being flushed (instead of skipping)
    if (video_state &&
        video_state->mp4_prebuffer_flushing.load(std::memory_order_acquire)) {
      // Queue this frame for later
      PendingFrame pf;
      pf.data = std::move(mp4_sample);
      pf.timestamp_us = mp4_sample_ts_us;
      pf.is_keyframe = mp4_sample_is_key;
      enqueue_pending_frame(std::move(pf));

      reset_mp4_sample();
      mp4_sample_ts_base_us =
          -1; // Reset timestamp base so we recalculate after flush
      return;
    }

    // If we have pending frames from during the flush, write them first
    if (!pending_frames_during_flush.empty()) {
      int64_t prebuffer_offset =
          video_state ? video_state->mp4_prebuffer_offset_ms.load(
                            std::memory_order_relaxed)
                      : 0;

      // Find the first keyframe in pending frames to establish timestamp base
      int64_t pending_ts_base_us = -1;
      for (const auto &pf : pending_frames_during_flush) {
        if (pf.is_keyframe) {
          pending_ts_base_us = pf.timestamp_us;
          break;
        }
      }
      // If no keyframe, use first frame's timestamp
      if (pending_ts_base_us < 0 && !pending_frames_during_flush.empty()) {
        pending_ts_base_us = pending_frames_during_flush.front().timestamp_us;
      }

      for (const auto &pf : pending_frames_during_flush) {
        int64_t relative_ts_us = pf.timestamp_us;
        if (pending_ts_base_us >= 0) {
          relative_ts_us -= pending_ts_base_us;
        }
        if (relative_ts_us < 0)
          relative_ts_us = 0;
        int64_t pts_ms = relative_ts_us / 1000 + prebuffer_offset;

        channel_recorder.writeVideo(pf.data.data(), pf.data.size(), pts_ms,
                                    pf.is_keyframe);
      }

      // Update timestamp base for subsequent live frames
      if (!pending_frames_during_flush.empty()) {
        mp4_sample_ts_base_us = pending_frames_during_flush.back().timestamp_us;
      }

      pending_frames_during_flush.clear();
    }
#endif

    bool waiting_for_idr =
        video_state
            ? video_state->mp4_waiting_for_idr.load(std::memory_order_relaxed)
            : false;
    if (waiting_for_idr) {
      if (!mp4_sample_is_key) {
        // Reset full state including timestamp base so next frame starts fresh
        reset_mp4_state();
        return;
      }
      int64_t required_ts = video_state
                                ? video_state->mp4_required_idr_ts_us.load(
                                      std::memory_order_relaxed)
                                : -1;
      if (required_ts >= 0 && mp4_sample_ts_us <= required_ts) {
        // Reset full state including timestamp base so next frame starts fresh
        reset_mp4_state();
        return;
      }
      // IDR accepted - timestamp base will be set from this frame's timestamp
      // when the next sample is accumulated (line 316)
      video_state->mp4_waiting_for_idr.store(false, std::memory_order_relaxed);
    }

    int64_t pts_ms = 0;
    if (mp4_sample_ts_us >= 0) {
      int64_t relative_ts_us = mp4_sample_ts_us;
      if (mp4_sample_ts_base_us >= 0) {
        relative_ts_us -= mp4_sample_ts_base_us;
      }
      if (relative_ts_us < 0) {
        relative_ts_us = 0;
      }
      pts_ms = relative_ts_us / 1000;

      // Add prebuffer offset so live frames continue after prebuffer frames
      int64_t prebuffer_offset =
          video_state ? video_state->mp4_prebuffer_offset_ms.load(
                            std::memory_order_relaxed)
                      : 0;
      if (prebuffer_offset > 0) {
        pts_ms += prebuffer_offset;
      }
    }
    if (mp4_sample_is_key && video_state) {
      video_state->mp4_last_idr_ts_us.store(mp4_sample_ts_us,
                                            std::memory_order_relaxed);
      video_state->mp4_required_idr_ts_us.store(mp4_sample_ts_us,
                                                std::memory_order_relaxed);
    }
    channel_recorder.writeVideo(mp4_sample.data(), mp4_sample.size(), pts_ms,
                                mp4_sample_is_key);
    reset_mp4_sample();
  };

  while (global_video[encChn]->running) {
    bool stream_is_h265 = false;
    if (video_state && video_state->stream && video_state->stream->format) {
      stream_is_h265 = (std::strcmp(video_state->stream->format, "H265") == 0);
    }

    if (video_state &&
        video_state->mp4_waiting_for_idr.load(std::memory_order_relaxed)) {
      uint64_t now_ms = monotonic_ms();
      uint64_t last_req =
          video_state->mp4_last_idr_request_ms.load(std::memory_order_relaxed);
      if (now_ms - last_req >= kIdrRequestIntervalMs) {
        IMP_Encoder_RequestIDR(encChn);
        video_state->mp4_last_idr_request_ms.store(now_ms,
                                                   std::memory_order_relaxed);
      }
    }

    /* bool helper to check if this is the active jpeg channel and a jpeg is
     * requested while the channel is inactive
     */
    bool jpeg_wants_frames = false;
    for (int j = 0; j < NUM_JPEG_CHANNELS; ++j) {
      auto jpeg_stream_state = global_jpeg[j];
      if (jpeg_stream_state && encChn == jpeg_stream_state->streamChn) {
        jpeg_wants_frames = true;
        break;
      }
    }
    run_for_jpeg = (jpeg_wants_frames && global_video[encChn]->run_for_jpeg);
    // Hardware IVS binds to the framesource of the channel it monitors. The
    // idle pause below disables that framesource, which starves the detector
    // and makes IMP_IVS_PollingResult time out forever, so keep the monitored
    // channel live the same way a JPEG tap does.
    bool ivs_monitors_channel =
        cfg->motion.enabled && cfg->motion.monitor_stream == encChn;
    bool bootstrap_requested = global_video[encChn]->bootstrap_requested.load(
        std::memory_order_relaxed);
    bool video_clients_active =
        global_video[encChn]->hasDataCallback.load(std::memory_order_relaxed);
    if (video_clients_active && !had_video_clients) {
      IMP_Encoder_RequestIDR(encChn);
      int flush_ret = IMP_Encoder_FlushStream(encChn);
      if (flush_ret != 0) {
        LOG_WARN("VideoWorker: IMP_Encoder_FlushStream("
                 << encChn << ") failed during subscriber startup");
      }
      ts_last_nonzero_us = 0;
      ts_last_frame_us = 0;
      ts_last_rtp_us = 0;
      ts_current_frame_us = 0;
      ts_have_current_frame = false;
    }
    had_video_clients = video_clients_active;

    /* now we need to verify that
     * 1. a client is connected (hasDataCallback)
     * 2. a jpeg is requested
     * 3. recording explicitly forces the video loop active
     */
    // Keep video loop active when prebuffer is enabled (even without RTSP
    // clients)
#ifdef PREBUFFER_ENABLED
    bool prebuffer_active = global_video[encChn]->prebuffer &&
                            global_video[encChn]->prebuffer->isEnabled();
#else
    bool prebuffer_active = false;
#endif
    if (video_clients_active || run_for_jpeg || bootstrap_requested ||
        global_force_video_active || prebuffer_active || ivs_monitors_channel) {
      int current_stream_fps = (video_state && video_state->stream)
                                   ? video_state->stream->fps
                                   : last_mp4_fps;
      if (current_stream_fps != last_mp4_fps) {
        last_mp4_fps = current_stream_fps;
        mp4_frame_switch_threshold_us =
            compute_frame_switch_threshold(last_mp4_fps);
      }
      if (IMP_Encoder_PollingStream(encChn,
                                    cfg->general.imp_polling_timeout_ms) == 0) {
        poll_timeout_streak = 0;  // reset watchdog on success
        recovery_cycles = 0;
        IMPEncoderStream stream;
        memset(&stream, 0, sizeof(stream));
        if (IMP_Encoder_GetStream(encChn, &stream, GET_STREAM_BLOCKING) != 0) {
          LOG_ERROR("IMP_Encoder_GetStream(" << encChn << ") failed");
          continue;
        }

        if (stream.packCount == 0) {
          IMP_Encoder_ReleaseStream(encChn, &stream);
          continue;
        }

        int64_t nominal_frame_step_us = 33333;
        if (video_state && video_state->stream &&
            video_state->stream->fps > 0) {
          nominal_frame_step_us = 1000000LL / video_state->stream->fps;
        }
        if (nominal_frame_step_us < 1000) {
          nominal_frame_step_us = 1000;
        }

        // SEI metadata active only when OSD (SEI) is explicitly enabled
        bool osd_sei_active = false;
        if (video_state && video_state->imp_encoder &&
            video_state->imp_encoder->osd &&
            cfg->osd.sei.enabled) {
          osd_sei_active = true;
        }
        bool sei_pending_for_frame = false;
        bool sei_inserted_for_frame = false;
        bool stream_is_h265_for_sei = false;
        if (video_state && video_state->stream &&
            video_state->stream->format) {
          stream_is_h265_for_sei =
              (strcmp(video_state->stream->format, "H265") == 0);
        }

        for (uint32_t i = 0; i < stream.packCount; ++i) {
          // Effective frame end: the T31 libimp never sets pack.frameEnd
          // (always false), which left the RTP marker bit unset and broke
          // frame-boundary detection in marker-based clients (go2rtc WebRTC
          // and MP4/MSE showed no video while ffmpeg/MediaMTX, which fall
          // back to timestamp changes, played fine).  IMP_Encoder_GetStream
          // returns exactly one encoded frame per call on all platforms, so
          // the last pack of the batch is by definition the end of frame.
          bool pack_is_frame_end =
              stream.pack[i].frameEnd || (i + 1 == stream.packCount);
          bool recorder_active = channel_recorder.isActive();
          bool recorder_accepts_samples = recorder_active;
          uint64_t recorder_generation = channel_recorder.generation();
          if (recorder_generation != mp4_recorder_generation) {
            mp4_recorder_generation = recorder_generation;
#ifdef PREBUFFER_ENABLED
            pending_frames_during_flush.clear();
#endif
            reset_mp4_state();
          }
          if ((!recorder_active || !recorder_accepts_samples) &&
              mp4_sample_ts_us != -1) {
            reset_mp4_state();
          }
          if (!recorder_accepts_samples) {
            mp4_sample_ts_base_us = -1;
            mp4_last_ts_us = 0;
            mp4_ts_offset_us = 0;
          }

          fps++;
          total_frames++;
          bps += stream.pack[i].length;

          // Use get_pack_slices so ring-buffer wrap-around on T31/T40/T41/C100
          // (where pack.offset + pack.length can exceed streamSize) is handled
          // correctly. When the pack wraps, copy both slices into a contiguous
          // temporary buffer; the rest of the loop sees a plain [start, end).
          auto slices = hal::encoder::get_pack_slices(stream, i);
          uint8_t *start;
          uint32_t length;
          if (slices.second_len > 0) {
            LOG_DDEBUG("video ch" << encChn << " pack[" << i
                                  << "] ring-buffer wrap: " << slices.first_len
                                  << "+" << slices.second_len << " bytes");
            wrap_buf.resize(slices.first_len + slices.second_len);
            std::memcpy(wrap_buf.data(), slices.first_ptr, slices.first_len);
            std::memcpy(wrap_buf.data() + slices.first_len, slices.second_ptr,
                        slices.second_len);
            start = wrap_buf.data();
            length = static_cast<uint32_t>(wrap_buf.size());
          } else {
            start = slices.first_ptr;
            length = slices.first_len;
          }
          uint8_t *end = start + length;
          bool frame_start = (i == 0) || stream.pack[i - 1].frameEnd;
          if (frame_start) {
            // Reset SEI state per frame
            sei_pending_for_frame = false;
            sei_inserted_for_frame = false;

            uint32_t frame_end_idx = i;
            while (frame_end_idx + 1 < stream.packCount &&
                   !stream.pack[frame_end_idx].frameEnd) {
              ++frame_end_idx;
            }

            int64_t frame_ts_us = 0;
            for (uint32_t j = i; j <= frame_end_idx; ++j) {
              if (stream.pack[j].timestamp > 0) {
                frame_ts_us = stream.pack[j].timestamp;
              }
            }

            if (frame_ts_us > 0) {
              if (frame_ts_us > ts_last_nonzero_us) {
                ts_last_nonzero_us = frame_ts_us;
              } else {
                frame_ts_us = ts_last_nonzero_us;
              }
            } else if (ts_last_nonzero_us > 0) {
              frame_ts_us = ts_last_nonzero_us;
            } else if (ts_last_frame_us > 0) {
              frame_ts_us = ts_last_frame_us + nominal_frame_step_us;
            }

            // Guard against IMP encoder timestamp domain transitions
            // (relative->rebased) which cause large forward jumps.
            if (ts_last_frame_us > 0 && frame_ts_us > ts_last_frame_us) {
              int64_t fwd_step = frame_ts_us - ts_last_frame_us;
              if (fwd_step > 2 * nominal_frame_step_us) {
                frame_ts_us = ts_last_frame_us + nominal_frame_step_us;
                ts_last_nonzero_us = frame_ts_us;
              }
            }

            if (ts_last_frame_us > 0 && frame_ts_us <= ts_last_frame_us) {
              frame_ts_us = ts_last_frame_us + nominal_frame_step_us;
            }
            if (frame_ts_us <= 0) {
              frame_ts_us = (ts_last_frame_us > 0)
                                ? (ts_last_frame_us + nominal_frame_step_us)
                                : nominal_frame_step_us;
            }

            ts_current_frame_us = frame_ts_us;
            ts_have_current_frame = true;

            // Peek ahead to detect if this frame is an IDR (for SEI insertion)
            if (osd_sei_active) {
              for (uint32_t j = i; j <= frame_end_idx; ++j) {
                uint32_t peek_len = 0;
                auto peek_slices = hal::encoder::get_pack_slices(stream, j);
                const uint8_t *peek_ptr =
                    peek_slices.second_len > 0
                        ? nullptr  // wrap case, skip (unlikely in first few packs)
                        : peek_slices.first_ptr;
                peek_len = peek_slices.first_len;
                if (peek_ptr && peek_len >= 5) {
                  uint32_t peek_nal_type = 0;
                  if (stream_is_h265_for_sei && peek_len >= 6) {
                    peek_nal_type = (peek_ptr[4] >> 1) & 0x3F;
                    if (peek_nal_type == 19 || peek_nal_type == 20) {
                      sei_pending_for_frame = true;
                      break;
                    }
                  } else {
                    peek_nal_type = peek_ptr[4] & 0x1F;
                    if (peek_nal_type == 5) {
                      sei_pending_for_frame = true;
                      break;
                    }
                  }
                }
              }
            }
          }

          int64_t pack_ts_us = stream.pack[i].timestamp;
          if (pack_ts_us > ts_last_nonzero_us) {
            ts_last_nonzero_us = pack_ts_us;
          }
          if (ts_have_current_frame && ts_current_frame_us > 0) {
            pack_ts_us = ts_current_frame_us;
          } else if (pack_ts_us <= 0 && ts_last_nonzero_us > 0) {
            pack_ts_us = ts_last_nonzero_us;
          }

          if (pack_is_frame_end && pack_ts_us > 0) {
            ts_last_frame_us = pack_ts_us;
          }

          // The recorder timeline outlives an RTSP session. When a client
          // connects, VideoWorker flushes the encoder and clears
          // ts_last_frame_us, so the frame-path guard below cannot see the
          // encoder's relative-to-rebased timestamp step and the MP4 PTS
          // jumps forward by the whole session age. Keep a recorder-scoped
          // last timestamp and fold each domain step into an offset so the
          // file stays continuous.
          int64_t mp4_ts_us = pack_ts_us;
          if (recorder_accepts_samples && mp4_ts_us > 0) {
            mp4_ts_us -= mp4_ts_offset_us;
            if (mp4_last_ts_us > 0 &&
                mp4_ts_us > mp4_last_ts_us + 2 * nominal_frame_step_us) {
              mp4_ts_offset_us +=
                  mp4_ts_us - (mp4_last_ts_us + nominal_frame_step_us);
              mp4_ts_us = mp4_last_ts_us + nominal_frame_step_us;
            } else if (mp4_last_ts_us > 0 && mp4_ts_us < mp4_last_ts_us) {
              mp4_ts_offset_us -=
                  (mp4_last_ts_us + nominal_frame_step_us) - mp4_ts_us;
              mp4_ts_us = mp4_last_ts_us + nominal_frame_step_us;
            }
            mp4_last_ts_us = mp4_ts_us;
          }

          int64_t rtsp_ts_us = pack_ts_us;
          if (rtsp_ts_us <= 0) {
            rtsp_ts_us = (ts_last_rtp_us > 0)
                             ? (ts_last_rtp_us + nominal_frame_step_us)
                             : nominal_frame_step_us;
          }
          constexpr int64_t kMinRtpStepUs = 12;
          if (ts_last_rtp_us > 0 && rtsp_ts_us <= ts_last_rtp_us) {
            rtsp_ts_us = ts_last_rtp_us + kMinRtpStepUs;
          }
          ts_last_rtp_us = rtsp_ts_us;

          uint32_t h264_nal = hal::encoder::get_h264_nal_type(stream.pack[i]);
          uint32_t h265_nal = hal::encoder::get_h265_nal_type(stream.pack[i]);

          ptrdiff_t raw_payload_len = end - (start + 4);
          if (raw_payload_len <= 0) {
            continue;
          }
          size_t payload_len = static_cast<size_t>(raw_payload_len);
          const uint8_t *payload_ptr = start + 4;

          bool nal_is_vps = false;
          bool nal_is_sps = false;
          bool nal_is_pps = false;
          bool nal_is_idr = false;
          bool nal_is_hevc_idr = false;

          auto append_length_prefixed_nal = [&](const uint8_t *src,
                                                size_t len) {
            if (!src || len == 0) {
              return;
            }
            size_t write_offset = mp4_sample.size();
            mp4_sample.resize(write_offset + 4 + len);
            uint8_t *dst = mp4_sample.data() + write_offset;
            uint32_t be_len = static_cast<uint32_t>(len);
            dst[0] = static_cast<uint8_t>((be_len >> 24) & 0xFF);
            dst[1] = static_cast<uint8_t>((be_len >> 16) & 0xFF);
            dst[2] = static_cast<uint8_t>((be_len >> 8) & 0xFF);
            dst[3] = static_cast<uint8_t>(be_len & 0xFF);
            std::memcpy(dst + 4, src, len);
          };

          if (payload_len > 0) {
            if (stream_is_h265) {
              if (payload_len >= 2) {
                h265_nal = (payload_ptr[0] >> 1) & 0x3F;
              }
            } else {
              h264_nal = payload_ptr[0] & 0x1F;
            }
          }

          // Detect data-partitioned H.264 NALs (types 2/3/4) which are
          // emitted by the Ingenic encoder at High profile and cannot be
          // decoded by FFmpeg or most clients.  Log once per channel so
          // the user knows to switch to Main profile (profile=1).
          if (!stream_is_h265 && (h264_nal == 2 || h264_nal == 3 || h264_nal == 4)) {
            static bool dp_warned[NUM_VIDEO_CHANNELS] = {};
            if (!dp_warned[encChn]) {
              dp_warned[encChn] = true;
              LOG_WARN("ch" << encChn
                       << " encoder emits data-partitioned NALs (type "
                       << h264_nal
                       << ").  Set stream profile=1 (Main) in prudynt.json "
                          "to fix FFmpeg decode errors.");
            }
          }

          if (stream_is_h265) {
            nal_is_vps = (h265_nal == 32);
            nal_is_sps = (h265_nal == 33);
            nal_is_pps = (h265_nal == 34);
            nal_is_hevc_idr = (h265_nal == 19 || h265_nal == 20);
          } else {
            nal_is_sps = (h264_nal == 7);
            nal_is_pps = (h264_nal == 8);
            nal_is_idr = (h264_nal == 5);
          }

          if (nal_is_vps || nal_is_sps || nal_is_pps) {
            std::lock_guard<std::mutex> lock(
                global_video[encChn]->codec_config_mutex);
            if (nal_is_vps) {
              global_video[encChn]->latest_vps.assign(start + 4, end);
              global_video[encChn]->have_vps = true;
            } else if (nal_is_sps) {
              global_video[encChn]->latest_sps.assign(start + 4, end);
              // Declare full-range luma + colour matrix in the SPS VUI so
              // players don't clip the near-full-range encoder output to
              // 16-235 (issue #1547).
              if (!global_video[encChn]->latest_sps.empty()) {
                if (stream_is_h265) {
                  global_video[encChn]->latest_sps = h265RewriteSpsVui(
                      global_video[encChn]->latest_sps.data(),
                      global_video[encChn]->latest_sps.size());
                } else {
                  global_video[encChn]->latest_sps = h264RewriteSpsVui(
                      global_video[encChn]->latest_sps.data(),
                      global_video[encChn]->latest_sps.size());
                }
              }
              // Normalize nal_ref_idc to 3: many H.264 parsers (go2rtc,
              // browsers) expect 0x67, not 0x27, for SPS NAL header.
              // H.265 NAL header layout differs (F|Type(6)|LayerId(1)),
              // so this normalization only applies to H.264.
              if (!stream_is_h265 && !global_video[encChn]->latest_sps.empty())
                global_video[encChn]->latest_sps[0] =
                    (global_video[encChn]->latest_sps[0] & 0x1F) | (3 << 5);
              // The Ingenic encoder always emits level 5.1 regardless of the
              // real frame size, which makes strict decoders bail and, worse,
              // under-sizes the decoder frame buffer for resolutions above
              // 1080p (overflow at a fixed macroblock row -> bitstream desync:
              // "Invalid level prefix" / "out of range intra chroma pred
              // mode" / "error while decoding MB").  Rewrite level_idc to the
              // minimum level that actually fits the stream resolution/fps.
              if (!stream_is_h265 &&
                  global_video[encChn]->latest_sps.size() >= 4) {
                uint8_t need = h264LevelForSps(
                    global_video[encChn]->latest_sps, video_state,
                    streamFps(video_state));
                global_video[encChn]->latest_sps[3] = need;
              }
              global_video[encChn]->have_sps = true;
            } else {
              global_video[encChn]->latest_pps.assign(start + 4, end);
              if (!stream_is_h265 && !global_video[encChn]->latest_pps.empty())
                global_video[encChn]->latest_pps[0] =
                    (global_video[encChn]->latest_pps[0] & 0x1F) | (3 << 5);
              global_video[encChn]->have_pps = true;
            }
          }

          if ((nal_is_idr || nal_is_hevc_idr) && video_state) {
            video_state->mp4_last_idr_ts_us.store(mp4_ts_us,
                                                  std::memory_order_relaxed);
          }

          if (recorder_accepts_samples &&
              payload_len > 0 &&
              !(nal_is_vps || nal_is_sps || nal_is_pps)) {
            bool pack_frame_end = pack_is_frame_end;

            if (mp4_sample_ts_us != -1 && !mp4_sample.empty()) {
              if (mp4_waiting_frame_end) {
                if (mp4_ts_us != mp4_sample_ts_us) {
                  flush_mp4_sample(recorder_active);
                }
              } else {
                int64_t delta = mp4_ts_us - mp4_sample_ts_us;
                if (delta <= 0 || delta >= mp4_frame_switch_threshold_us) {
                  flush_mp4_sample(recorder_active);
                }
              }
            }

            if (mp4_sample_ts_us == -1) {
              mp4_sample_ts_us = mp4_ts_us;
              if (mp4_sample_ts_base_us == -1) {
                mp4_sample_ts_base_us = mp4_ts_us;
              }
            }

            if (mp4_sample.empty()) {
              mp4_sample.reserve(stream.packCount * 512);
            }

            bool waiting_for_idr_flag =
                video_state ? video_state->mp4_waiting_for_idr.load(
                                  std::memory_order_relaxed)
                            : false;
            if (mp4_sample.empty() && waiting_for_idr_flag &&
                !mp4_inserted_codec_config && video_state) {
              std::lock_guard<std::mutex> lock(
                  video_state->codec_config_mutex);
              // For H.265, prepend VPS before SPS
              if (!video_state->latest_vps.empty()) {
                append_length_prefixed_nal(video_state->latest_vps.data(),
                                           video_state->latest_vps.size());
              }
              append_length_prefixed_nal(video_state->latest_sps.data(),
                                         video_state->latest_sps.size());
              append_length_prefixed_nal(video_state->latest_pps.data(),
                                         video_state->latest_pps.size());
              mp4_inserted_codec_config = true;
            }

            // SEI metadata: prepend SEI NAL before first slice NAL of
            // each IDR frame so OSD metadata is saved into MP4 recordings.
            if (mp4_sample.empty() && sei_pending_for_frame &&
                video_state && video_state->imp_encoder &&
                video_state->imp_encoder->osd) {
              std::string sei_json =
                  video_state->imp_encoder->osd->getSEIJson();
              if (!sei_json.empty()) {
                std::vector<uint8_t> sei_nal =
                    SEIWriter::buildSEI(stream_is_h265_for_sei, sei_json);
                if (sei_nal.size() > 4) {
                  // Strip 4-byte Annex B start code and convert
                  // to length-prefixed format for MP4
                  append_length_prefixed_nal(sei_nal.data() + 4,
                                             sei_nal.size() - 4);
                }
              }
            }

            append_length_prefixed_nal(start + 4, payload_len);

            if (nal_is_idr || nal_is_hevc_idr) {
              mp4_sample_is_key = true;
            }

            if (pack_frame_end) {
              flush_mp4_sample(recorder_active);
            } else {
              mp4_waiting_frame_end = true;
            }
          }

          if (global_video[encChn]->hasDataCallback) {
            // Add frame boundary metadata for complete frame detection
            static uint32_t frame_counter = 0;
            if (frame_start) {
              frame_counter++; // New frame starting
            }
            uint32_t current_frame_id = frame_counter;

            if (global_video[encChn]->idr == false) {
              if (nal_is_sps || nal_is_pps || nal_is_idr || nal_is_hevc_idr) {
                global_video[encChn]->idr = true;
              }
            }

            // SEI metadata insertion: inject SEI NAL before first IDR slice
            if (sei_pending_for_frame && !sei_inserted_for_frame &&
                (nal_is_idr || nal_is_hevc_idr)) {
              sei_inserted_for_frame = true;
              auto *osd_ptr = video_state->imp_encoder->osd;
              if (osd_ptr) {
                std::string sei_json = osd_ptr->getSEIJson();
                if (!sei_json.empty()) {
                  std::vector<uint8_t> sei_nal =
                      SEIWriter::buildSEI(stream_is_h265_for_sei, sei_json);
                  if (!sei_nal.empty()) {
                    H264NALUnit sei_unit;
                    sei_unit.data = std::make_shared<std::vector<uint8_t>>(
                        std::move(sei_nal));
                    sei_unit.frame_id = current_frame_id;
                    sei_unit.imp_ts = rtsp_ts_us;
                    gettimeofday(&sei_unit.time, nullptr);
                    sei_unit.is_frame_start = false;
                    sei_unit.is_frame_end = false;
                    sei_unit.is_keyframe = true;
                    sei_unit.packet_index = 0;
                    sei_unit.packet_count = 1;
                    // Fan SEI NAL out to video taps so RTSP clients
                    // receive OSD metadata alongside the IDR frame.  Each
                    // write shares the buffer, no per-tap copy.
                    {
                      std::lock_guard<std::mutex> tap_lock(
                          global_video[encChn]->tap_mutex);
                      taps_copy = global_video[encChn]->video_taps;
                    }
                    for (auto &tap : taps_copy) {
                      if (auto queue = tap.queue.lock()) {
                        queue->write(sei_unit);
                      }
                    }
                  }
                }
              }
            }

            const bool privacy_active =
                global_video[encChn]->privacy_requested.load(
                    std::memory_order_acquire);
            if (global_video[encChn]->idr == true && !privacy_active) {
              // Fill one pooled buffer, rewrite in place, then fan the same
              // buffer out to every tap by reference.  The pool reclaims the
              // storage when the last tap drops its reference.
              size_t payload_len_hint = static_cast<size_t>(end - start);
              auto nalu_data =
                  pooledBuffer(video_state->nalu_pool, payload_len_hint);
              nalu_data->insert(nalu_data->end(), start + 4, end);

              // Same VUI rewrite as latest_sps, applied to the in-band SPS
              // the RTSP tap forwards every GOP (issue #1547).
              if (nal_is_sps && !nalu_data->empty()) {
                if (stream_is_h265) {
                  *nalu_data = h265RewriteSpsVui(nalu_data->data(),
                                                 nalu_data->size());
                } else {
                  *nalu_data = h264RewriteSpsVui(nalu_data->data(),
                                                 nalu_data->size());
                }
              }

              // Normalize nal_ref_idc to 3 for SPS/PPS in the in-band
              // stream (the RTP data that RTSP clients like go2rtc see).
              // H.265 NAL header layout differs (F|Type(6)|LayerId(1)),
              // so this normalization only applies to H.264.
              if (!stream_is_h265 && (nal_is_sps || nal_is_pps) &&
                  !nalu_data->empty())
                (*nalu_data)[0] = ((*nalu_data)[0] & 0x1F) | (3 << 5);
              // Rewrite H264 level_idc in the inline SPS to match latest_sps
              // (minimum level that fits the real resolution/fps).
              if (nal_is_sps && !stream_is_h265 && nalu_data->size() >= 4) {
                uint8_t need = h264LevelForSps(*nalu_data, video_state,
                                               streamFps(video_state));
                (*nalu_data)[3] = need;
              }

              // Capture wall-clock time now so taps inherit it.
              struct timeval nal_time;
              gettimeofday(&nal_time, nullptr);

              {
                std::lock_guard<std::mutex> tap_lock(
                    global_video[encChn]->tap_mutex);
                taps_copy = global_video[encChn]->video_taps;
              }
              for (auto &tap : taps_copy) {
                if (auto queue = tap.queue.lock()) {
                  H264NALUnit tap_nalu;
                  tap_nalu.data = nalu_data; // shared reference, no copy
                  tap_nalu.imp_ts = rtsp_ts_us;
                  tap_nalu.time = nal_time;
                  tap_nalu.frame_id = current_frame_id;
                  tap_nalu.packet_index = i;
                  tap_nalu.packet_count = stream.packCount;
                  tap_nalu.is_frame_start = frame_start;
                  tap_nalu.is_frame_end = pack_is_frame_end;
                  tap_nalu.is_keyframe = (nal_is_idr || nal_is_hevc_idr ||
                                          nal_is_vps || nal_is_sps ||
                                          nal_is_pps);
                  queue->write(std::move(tap_nalu));
                  if (tap.notify) {
                    tap.notify();
                  }
                }
              }
              // No explicit return: nalu_data's pool deleter recycles the
              // buffer once the last tap reference is gone.
            }

            // Privacy: the scene fan-out above is skipped while privacy is
            // active. Emit the cached black keyframe once per client set so
            // clients display black; nothing of the scene is transmitted.
            // Privacy: the scene fan-out above is skipped while privacy is
            // active. Emit the cover once per encoded frame (first NAL of the
            // frame) so the stream keeps the encoder's frame rate and timeline;
            // emitting it at a lower rate leaves RTSP clients with sparse,
            // repeating timestamps.
            if (global_video[encChn]->idr == true && privacy_active && i == 0) {
              auto &black_au = global_video[encChn]->privacy_black_au;
              if (!black_au.empty()) {
                std::vector<std::pair<const uint8_t *, size_t>> nals;
                size_t pos = 0, nal_start = 0;
                if (black_au.size() >= 4 && black_au[0] == 0 &&
                    black_au[1] == 0 && black_au[2] == 0 && black_au[3] == 1) {
                  pos = 4;
                  nal_start = 4;
                }
                for (; pos + 4 <= black_au.size();) {
                  if (black_au[pos] == 0 && black_au[pos + 1] == 0 &&
                      black_au[pos + 2] == 0 && black_au[pos + 3] == 1) {
                    if (pos > nal_start)
                      nals.emplace_back(black_au.data() + nal_start,
                                        pos - nal_start);
                    pos += 4;
                    nal_start = pos;
                  } else {
                    ++pos;
                  }
                }
                if (nal_start < black_au.size())
                  nals.emplace_back(black_au.data() + nal_start,
                                    black_au.size() - nal_start);

                struct timeval black_time;
                gettimeofday(&black_time, nullptr);
                std::vector<VideoTapEntry> black_taps;
                {
                  std::lock_guard<std::mutex> tap_lock(
                      global_video[encChn]->tap_mutex);
                  black_taps = global_video[encChn]->video_taps;
                }
                // The access unit is built as SPS + PPS + CAVLC twin PPS +
                // IDR. Clients already have the SPS/PPS from the SDP/avcC, so
                // send only the twin PPS (the cover references it) and the IDR.
                // Re-sending SPS/PPS every frame is a sequence header per frame
                // and makes clients thrash and buffer.
                const size_t first_k = nals.size() >= 2 ? nals.size() - 2 : 0;
                const size_t count = nals.size() - first_k;
                for (size_t k = first_k; k < nals.size(); ++k) {
                  const size_t idx = k - first_k;
                  auto data = std::make_shared<std::vector<uint8_t>>(
                      nals[k].first, nals[k].first + nals[k].second);
                  for (auto &tap : black_taps) {
                    if (auto queue = tap.queue.lock()) {
                      H264NALUnit unit;
                      unit.data = data;
                      unit.imp_ts = rtsp_ts_us;
                      unit.time = black_time;
                      unit.frame_id = current_frame_id;
                      unit.packet_index = static_cast<uint32_t>(idx);
                      unit.packet_count = static_cast<uint32_t>(count);
                      unit.is_frame_start = (idx == 0);
                      unit.is_frame_end = (idx + 1 == count);
                      unit.is_keyframe = true;
                      queue->write(std::move(unit));
                      if (tap.notify)
                        tap.notify();
                    }
                  }
                }
                global_video[encChn]->privacy_black_sent.store(
                    true, std::memory_order_release);
                LOG_DEBUG("privacy: injected black keyframe on ch"
                          << encChn << " (" << nals.size() << " NALs)");
              }
            }
#if defined(USE_AUDIO_STREAM_REPLICATOR)
            /* Wake the audio thread when video data is flowing so the
             * audio grabber / encoder stays in sync with video activity. */
            if (cfg->audio.input_enabled && !global_audio[0]->active &&
                !global_restart) {
              LOG_DDEBUG("NOTIFY AUDIO " << !global_audio[0]->active << " "
                                         << cfg->audio.input_enabled);
              global_audio[0]->should_grab_frames.notify_one();
            }
#endif
          }

#ifdef PREBUFFER_ENABLED
          // Capture frame for prebuffer if enabled
          // This is OUTSIDE the hasDataCallback block so prebuffer works
          // without RTSP clients Accumulate all NAL units (except SPS/PPS) into
          // prebuffer_sample, flush on frameEnd
          if (global_video[encChn]->prebuffer &&
              global_video[encChn]->prebuffer->isEnabled()) {
            // Skip VPS/SPS/PPS for prebuffer (they're in the avcC/hvcC)
            if (!(nal_is_vps || nal_is_sps || nal_is_pps) && payload_len > 0) {
              // Set timestamp from first NAL unit of frame
              if (prebuffer_sample_ts_us == -1) {
                prebuffer_sample_ts_us = stream.pack[i].timestamp;
              }

              // SEI metadata for prebuffer: prepend SEI NAL before first
              // slice NAL of each IDR frame so OSD metadata reaches MP4
              // recordings via the pre-trigger buffer.
              if (prebuffer_sample.empty() && sei_pending_for_frame &&
                  video_state && video_state->imp_encoder &&
                  video_state->imp_encoder->osd) {
                std::string sei_json =
                    video_state->imp_encoder->osd->getSEIJson();
                if (!sei_json.empty()) {
                  std::vector<uint8_t> sei_nal =
                      SEIWriter::buildSEI(stream_is_h265_for_sei, sei_json);
                  if (sei_nal.size() > 4) {
                    // Strip 4-byte Annex B start code and convert
                    // to length-prefixed format for MP4
                    size_t woff = prebuffer_sample.size();
                    prebuffer_sample.resize(woff + 4 + sei_nal.size() - 4);
                    uint8_t *d = prebuffer_sample.data() + woff;
                    uint32_t be_len =
                        static_cast<uint32_t>(sei_nal.size() - 4);
                    d[0] = static_cast<uint8_t>((be_len >> 24) & 0xFF);
                    d[1] = static_cast<uint8_t>((be_len >> 16) & 0xFF);
                    d[2] = static_cast<uint8_t>((be_len >> 8) & 0xFF);
                    d[3] = static_cast<uint8_t>(be_len & 0xFF);
                    std::memcpy(d + 4, sei_nal.data() + 4,
                                sei_nal.size() - 4);
                  }
                }
              }

              // Mark as keyframe if any NAL is IDR
              if (nal_is_idr || nal_is_hevc_idr) {
                prebuffer_sample_is_key = true;
              }

              // Append length-prefixed NAL unit (same format as MP4)
              size_t write_offset = prebuffer_sample.size();
              prebuffer_sample.resize(write_offset + 4 + payload_len);
              uint8_t *dst = prebuffer_sample.data() + write_offset;
              uint32_t be_len = static_cast<uint32_t>(payload_len);
              dst[0] = static_cast<uint8_t>((be_len >> 24) & 0xFF);
              dst[1] = static_cast<uint8_t>((be_len >> 16) & 0xFF);
              dst[2] = static_cast<uint8_t>((be_len >> 8) & 0xFF);
              dst[3] = static_cast<uint8_t>(be_len & 0xFF);
              std::memcpy(dst + 4, start + 4, payload_len);

              // Flush on frame end
              if (pack_is_frame_end) {
                flush_prebuffer_sample();
              }
            }
          }
#endif
        }

        // Ensure final packet guarantees callback
        // Even if last write failed silently in edge cases,
        // call callback again to ensure last packet is processed
        if (global_video[encChn]->hasDataCallback && stream.packCount > 0) {
          std::unique_lock<std::mutex> lock_stream{
              global_video[encChn]->onDataCallbackLock};
          if (global_video[encChn]->onDataCallback) {
            global_video[encChn]->onDataCallback();
          }
        }

        IMP_Encoder_ReleaseStream(encChn, &stream);

        ms = WorkerUtils::tDiffInMs(&global_video[encChn]->stream->stats.ts);
        if (ms > 1000) {
          /* currently we write into osd and stream stats,
           * osd will be removed and redesigned in future
           */
          global_video[encChn]->stream->stats.bps = bps;
          cfg->osd.stats.bps = bps;
          global_video[encChn]->stream->stats.fps = fps;
          cfg->osd.stats.fps = fps;

          fps = 0;
          bps = 0;
          gettimeofday(&global_video[encChn]->stream->stats.ts, NULL);
          cfg->osd.stats.ts =
              global_video[encChn]->stream->stats.ts;
          /*
          IMPEncoderCHNStat encChnStats;
          IMP_Encoder_Query(channel->encChn, &encChnStats);
          LOG_DEBUG("ChannelStats::" << channel->encChn <<
                      ", registered:" << encChnStats.registered <<
                      ", leftPics:" << encChnStats.leftPics <<
                      ", leftStreamBytes:" << encChnStats.leftStreamBytes <<
                      ", leftStreamFrames:" << encChnStats.leftStreamFrames <<
                      ", curPacks:" << encChnStats.curPacks <<
                      ", work_done:" << encChnStats.work_done);
          */
          if (global_video[encChn]->idr_fix) {
            IMP_Encoder_RequestIDR(encChn);
            global_video[encChn]->idr_fix--;
          }
        }
      } else {
        LOG_DDEBUG("IMP_Encoder_PollingStream("
                   << encChn << ", " << cfg->general.imp_polling_timeout_ms
                   << ") timeout !");

        // Encoder watchdog: after consecutive polling timeouts, the
        // encoder pipeline may have stalled (e.g. DMA buffer exhaustion
        // at 1080p).  Force-cycle the encoder to recover.
        poll_timeout_streak++;
        if (poll_timeout_streak >= 10) {
          poll_timeout_streak = 0;
          // A channel that has never produced a frame was likely rejected
          // by an old tx-isp driver's single-buffer-only schedule: nrVBs=2
          // is accepted by CreateChn/EnableChn but the kernel never starts
          // the schedule.  Re-attribute the framesource with nrVBs=1 once;
          // otherwise do the normal force-cycle (covers stalls where the
          // channel produced frames before dying).
          if (total_frames == 0 && !fs_fallback_done &&
              global_video[encChn]->imp_framesource &&
              global_video[encChn]->imp_framesource->canFallbackToSingleBuffer()) {
            fs_fallback_done = true;
            LOG_WARN("Encoder ch" << encChn << ": no frames since start --- "
                     "retrying framesource with nrVBs=1 (old tx-isp driver?)");
            IMP_Encoder_StopRecvPic(encChn);
            int fret = global_video[encChn]->imp_framesource
                           ->fallbackToSingleBuffer();
            if (fret == 0 && IMP_Encoder_StartRecvPic(encChn) == 0) {
              IMP_Encoder_RequestIDR(encChn);
              LOG_INFO("Encoder ch" << encChn << ": nrVBs=1 fallback complete");
            } else {
              LOG_ERROR("Encoder ch" << encChn
                       << ": nrVBs=1 fallback failed (ret=" << fret << ")");
            }
          } else if (recovery_cycles < kMaxEncoderRecoveryCycles) {
            recovery_cycles++;
            LOG_WARN("Encoder ch" << encChn << ": 10 consecutive polling "
                     "timeouts --- force-cycling encoder to recover ("
                     << recovery_cycles << "/" << kMaxEncoderRecoveryCycles
                     << ")");
            IMP_Encoder_StopRecvPic(encChn);
            IMP_FrameSource_DisableChn(encChn);
            IMP_FrameSource_EnableChn(encChn);
            if (IMP_Encoder_StartRecvPic(encChn) == 0) {
              IMP_Encoder_RequestIDR(encChn);
              LOG_INFO("Encoder ch" << encChn << ": recovery cycle complete");
            } else {
              LOG_ERROR("Encoder ch" << encChn << ": StartRecvPic failed "
                        "during recovery");
            }
          } else if (recovery_cycles == kMaxEncoderRecoveryCycles) {
            recovery_cycles++;
            LOG_ERROR("Encoder ch" << encChn << ": giving up after "
                      << kMaxEncoderRecoveryCycles << " recovery cycles with "
                      "no frames; not restarting the capture device again");
          }
        }
      }
    } else if (global_video[encChn]->onDataCallback == nullptr &&
               !global_restart_video && !global_video[encChn]->run_for_jpeg &&
               !bootstrap_requested && !global_force_video_active &&
               !prebuffer_active) {
      LOG_DDEBUG("VIDEO LOCK"
                 << " channel:" << encChn << " hasCallbackIsNull:"
                 << (global_video[encChn]->onDataCallback == nullptr)
                 << " restartVideo:" << global_restart_video
                 << " runForJpeg:" << global_video[encChn]->run_for_jpeg
                 << " bootstrapRequested:" << bootstrap_requested);

      global_video[encChn]->stream->stats.bps = 0;
      global_video[encChn]->stream->stats.fps = 0;
      cfg->osd.stats.bps = 0;
      cfg->osd.stats.fps = 0;

      std::unique_lock<std::mutex> lock_stream{mutex_main};
      global_video[encChn]->active = false;
      // Re-evaluated on every notification. A bare wait() loses the wakeup
      // from video_consumer_add() if it lands between this check and the wait:
      // the substream encoder then stays paused while an HTTP fMP4 client waits
      // for frames, so the client only ever gets the cached init segment and
      // the browser preview stalls, drifts and resyncs forever.
      auto wake = [&]() -> bool {
        return global_video[encChn]->onDataCallback != nullptr ||
               global_video[encChn]->hasDataCallback.load(
                   std::memory_order_relaxed) ||
               global_restart_video || global_video[encChn]->run_for_jpeg ||
               global_video[encChn]->bootstrap_requested.load(
                   std::memory_order_relaxed) ||
               global_force_video_active ||
#ifdef PREBUFFER_ENABLED
               (global_video[encChn]->prebuffer &&
                global_video[encChn]->prebuffer->isEnabled()) ||
#endif
               false;
      };
      while (!wake()) {
        // Pause the idle substream so an unwatched channel doesn't burn
        // scaler + encoder cycles. ch0 stays up: it feeds the JPEG preview.
        if (encChn > 0 && !global_video[encChn]->encoder_paused) {
          IMP_Encoder_StopRecvPic(encChn);
          if (global_video[encChn]->imp_framesource)
            global_video[encChn]->imp_framesource->disable();
          global_video[encChn]->encoder_paused = true;
          LOG_INFO("stream" << encChn << ": encoder paused (idle)");
        }
        global_video[encChn]->should_grab_frames.wait(lock_stream, wake);
      }

      if (global_video[encChn]->encoder_paused) {
        if (global_video[encChn]->imp_framesource)
          global_video[encChn]->imp_framesource->enable();
        IMP_Encoder_StartRecvPic(encChn);
        IMP_Encoder_RequestIDR(encChn);
        // StopRecvPic leaves the encoded frames in the channel buffer. Drop
        // them so a resumed stream starts live instead of replaying frames
        // buffered while it was paused.
        int flush_ret = IMP_Encoder_FlushStream(encChn);
        if (flush_ret != 0) {
          LOG_WARN("stream" << encChn << ": IMP_Encoder_FlushStream("
                            << encChn << ") failed: " << flush_ret);
        }
        global_video[encChn]->encoder_paused = false;
        LOG_INFO("stream" << encChn << ": encoder resumed");
      }

      global_video[encChn]->active = true;
      global_video[encChn]->is_activated.release();

      // unlock audio
      global_audio[0]->should_grab_frames.notify_one();

      LOG_DDEBUG("VIDEO UNLOCK" << " channel:" << encChn);
    }
  }
}

void *VideoWorker::thread_entry(void *arg) {
  StartHelper *sh = static_cast<StartHelper *>(arg);
  int encChn = sh->encChn;

  WorkerUtils::setCurrentThreadName(("video" + std::to_string(encChn)).c_str());

  LOG_DEBUG("Start stream_grabber thread for stream " << encChn);

  int ret;

  global_video[encChn]->imp_framesource = IMPFramesource::createNew(
      global_video[encChn]->stream, &cfg->sensor, encChn);
  global_video[encChn]->imp_encoder =
      IMPEncoder::createNew(global_video[encChn]->stream, encChn, encChn,
                            encChn, global_video[encChn]->name);
  if (!global_video[encChn]->imp_encoder) {
    LOG_ERROR("Failed to create encoder for stream " << encChn);
    sh->has_started.release();
    if (global_video[encChn]->imp_framesource) {
      delete global_video[encChn]->imp_framesource;
      global_video[encChn]->imp_framesource = nullptr;
    }
    return 0;
  }

  // JPEG channels join this group now, while no frame flows: the vendor
  // samples register every channel before the framesource starts, and on T23
  // registering one into a group that is already encoding stopped the IPU
  // and left every stream without frames until a reboot.
  JPEGWorker::prepare_channels(encChn);

  global_video[encChn]->imp_framesource->enable();
  global_video[encChn]->run_for_jpeg = false;

  // inform main that initialization is complete
  sh->has_started.release();

#ifdef PREBUFFER_ENABLED
  // Initialize prebuffer if enabled
  if (cfg->recorder.prebuffer_enabled) {
    global_video[encChn]->prebuffer = std::make_unique<PreTriggerBuffer>();
    int fps =
        global_video[encChn]->stream ? global_video[encChn]->stream->fps : 25;
    bool init_success = global_video[encChn]->prebuffer->init(
        cfg->recorder.prebuffer_seconds, fps,
        cfg->recorder.prebuffer_max_memory_mb,
        cfg->recorder.prebuffer_keyframe_only);
    if (init_success) {
      LOG_INFO("PreTriggerBuffer initialized for channel " << encChn);
    } else {
      LOG_WARN("Failed to initialize PreTriggerBuffer for channel " << encChn);
      global_video[encChn]->prebuffer.reset();
    }
  }
#endif

  ret = IMP_Encoder_StartRecvPic(encChn);
  LOG_DEBUG_OR_ERROR(ret, "IMP_Encoder_StartRecvPic(" << encChn << ")");
  if (ret != 0)
    return 0;
  // Flush immediately after starting the encoder so the ring buffer contains
  // only a fresh IDR with consistent timestamps.  Without this, the IMP
  // encoder begins with a relative counter (starting at 0) and transitions to
  // absolute system uptime at the first GOP boundary (~4 s), causing a large
  // forward timestamp jump visible to the first RTSP client that connects.
  IMP_Encoder_RequestIDR(encChn);
  IMP_Encoder_FlushStream(encChn);
  LOG_DEBUG("IMPEncoder flush after StartRecvPic("
            << encChn << ") to clear startup timestamp transition");

  /* 'active' indicates, the thread is activly polling and grabbing images
   * 'running' describes the runlevel of the thread, if this value is set to
   * false the thread exits and cleanup all ressources
   */
  global_video[encChn]->active = true;
  global_video[encChn]->running = true;
  VideoWorker worker(encChn);
  worker.run();

  LOG_DEBUG("VideoWorker ch" << encChn << " run loop exited, cleaning up...");

  const bool held = global_video[encChn]->hold_teardown.load();

#if defined(PLATFORM_T23)
  // A held worker is part of a hot restart: main waits for it, so it must
  // reach the hand-off below even if a shutdown came in meanwhile.
  if (!held && global_shutdown_requested.load(std::memory_order_relaxed)) {
    LOG_WARN("T23 shutdown: skipping video teardown for channel " << encChn);
    return 0;
  }
#endif

  ret = IMP_Encoder_StopRecvPic(encChn);
  LOG_DEBUG("IMP_Encoder_StopRecvPic(" << encChn << ") = " << ret);

  if (held) {
    global_video[encChn]->recv_stopped.release();
    global_video[encChn]->teardown_go.acquire();
  }

  if (global_video[encChn]->imp_framesource) {
    global_video[encChn]->imp_framesource->disable();

    if (global_video[encChn]->imp_encoder) {
      global_video[encChn]->imp_encoder->deinit();
      delete global_video[encChn]->imp_encoder;
      global_video[encChn]->imp_encoder = nullptr;
    }
  }

#ifdef PREBUFFER_ENABLED
  // Cleanup prebuffer
  if (global_video[encChn]->prebuffer) {
    global_video[encChn]->prebuffer.reset();
    LOG_DEBUG("PreTriggerBuffer cleaned up for channel " << encChn);
  }
#endif

  LOG_DEBUG("VideoWorker ch" << encChn << " thread exiting");
  return 0;
}
