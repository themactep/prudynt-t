#pragma once

#include <cerrno>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif

namespace FdUtils {

inline void setCloexec(int fd) {
  if (fd < 0)
    return;
  int flags = ::fcntl(fd, F_GETFD);
  if (flags >= 0)
    ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

inline int socketCloexec(int domain, int type, int protocol) {
#ifdef SOCK_CLOEXEC
  int fd = ::socket(domain, type | SOCK_CLOEXEC, protocol);
  if (fd >= 0 || errno != EINVAL)
    return fd;
#endif
  int sfd = ::socket(domain, type, protocol);
  if (sfd >= 0)
    setCloexec(sfd);
  return sfd;
}

// Execute path directly without a shell and close descriptors >= 3 in the
// child so sockets and vendor device handles do not leak across exec.
inline int runScript(const char *path, const char *arg) {
  if (!path || !*path)
    return -1;

  long max_fd = ::sysconf(_SC_OPEN_MAX);
  if (max_fd < 3 || max_fd > 65536)
    max_fd = 65536;

  pid_t pid = ::fork();
  if (pid < 0)
    return -1;

  if (pid == 0) {
#if defined(__linux__) && defined(SYS_close_range)
    if (::syscall(SYS_close_range, 3U, ~0U, 0U) != 0)
#endif
    {
      for (int fd = 3; fd < static_cast<int>(max_fd); ++fd)
        ::close(fd);
    }

    if (arg)
      ::execl(path, path, arg, static_cast<char *>(nullptr));
    else
      ::execl(path, path, static_cast<char *>(nullptr));
    ::_exit(127);
  }

  int status = 0;
  while (::waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR)
      return -1;
  }
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

} // namespace FdUtils
