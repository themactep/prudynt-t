#ifndef WORKERUTILS_HPP
#define WORKERUTILS_HPP

#include "stream/binary_semaphore.hpp"
#include <atomic>
#include <pthread.h>
#include <sys/time.h>

// Struct used for signaling thread startup completion
struct StartHelper {
  int encChn;
  binary_semaphore_compat has_started{0};
};

namespace WorkerUtils {

unsigned long long tDiffInMs(struct timeval *startTime);

// Set the calling thread's name for top -H and /proc/<tid>/comm. The kernel
// truncates to 15 bytes.
void setCurrentThreadName(const char *name);

// Sets running before the thread exists, so a stop that comes while the
// thread is still starting knows there is a thread to join.
inline int startThread(pthread_t &thread, std::atomic<bool> &running,
                       void *(*entry)(void *), void *arg) {
  running = true;
  int ret = pthread_create(&thread, nullptr, entry, arg);
  if (ret != 0)
    running = false;
  return ret;
}

} // namespace WorkerUtils

#endif // WORKERUTILS_HPP
