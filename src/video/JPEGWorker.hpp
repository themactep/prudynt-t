#ifndef JPEG_WORKER_HPP
#define JPEG_WORKER_HPP

#include "video/IMPEncoder.hpp"

class JPEGWorker {
public:
  explicit JPEGWorker(int jpgChnIndex, int impEncChn);
  ~JPEGWorker();

  // Create and register the JPEG channels fed by video stream encChn. Call
  // from the video worker before its framesource is enabled: on T23 a
  // channel registered into a group that is already encoding can stop the
  // pipeline for good. The channel stays idle until a worker starts it.
  static void prepare_channels(int encChn);
  // Destroy a channel whose worker never ran. Call before its group goes.
  static void release_channel(int jpgChn);
  // Start the worker thread for a prepared channel; ensure_running is the
  // gated form used by snapshot and MJPEG requests.
  static bool start_worker(int jpgChn);
  static bool ensure_running(int jpgChn);
  // main refuses lazy starts while video is down or restarting.
  static void block_starts();
  static void allow_starts();
  static void *thread_entry(void *arg);

private:
  void run();
  int save_jpeg_stream(int fd, IMPEncoderStream *stream);

  int jpgChn;
  int impEncChn;
};

#endif // JPEG_PROCESSOR_HPP
