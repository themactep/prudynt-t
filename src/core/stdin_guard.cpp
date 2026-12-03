// libimp (T23 1.3.0) calls close(0) when it tears down things it never made,
// e.g. IMP_Encoder_DestroyChn() in the T23 pre-clean. If 0 is free, that close
// hits whatever was opened next, such as a client socket or /dev/soc_vpu. So
// 0 stays on /dev/null and close(0) is ignored. A close() defined in the
// program also takes libimp's calls, in static and dynamic builds.
#include "core/stdin_guard.hpp"

#include <atomic>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
using CloseFn = int (*)(int);
std::atomic<CloseFn> next_close{nullptr};
std::atomic<bool> guarding{false};
std::atomic<unsigned> ignored{0};
} // namespace

extern "C" int close(int fd) {
  if (fd == STDIN_FILENO && guarding.load(std::memory_order_relaxed)) {
    ignored.fetch_add(1, std::memory_order_relaxed);
    return 0;
  }
  // dlsym finds no next close() in a static build; use the system call.
  CloseFn next = next_close.load(std::memory_order_relaxed);
  return next ? next(fd) : static_cast<int>(syscall(SYS_close, fd));
}

bool reserve_stdin() {
  next_close.store(reinterpret_cast<CloseFn>(dlsym(RTLD_NEXT, "close")),
                   std::memory_order_relaxed);
  int null_fd = open("/dev/null", O_RDWR);
  if (null_fd < 0)
    return false;
  if (null_fd != STDIN_FILENO) {
    const bool moved = dup2(null_fd, STDIN_FILENO) == STDIN_FILENO;
    close(null_fd);
    if (!moved)
      return false;
  }
  guarding.store(true);
  return true;
}

unsigned ignored_stdin_closes() {
  return ignored.load(std::memory_order_relaxed);
}
