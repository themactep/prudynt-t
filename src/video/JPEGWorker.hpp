#ifndef JPEG_WORKER_HPP
#define JPEG_WORKER_HPP

#include "video/IMPEncoder.hpp"

class JPEGWorker {
public:
  explicit JPEGWorker(int jpgChnIndex, int impEncChn);
  ~JPEGWorker();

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
