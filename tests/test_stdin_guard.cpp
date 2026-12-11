// close(0) must be ignored from the program and, on Linux, from a library
// built without knowing about the guard, as libimp is.
#include "core/stdin_guard.hpp"

#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef WITH_FAKE_LIB
extern "C" void fake_imp_destroy_missing_channel();
#endif

static bool is_dev_null(int fd) {
  struct stat a{}, b{};
  return fstat(fd, &a) == 0 && stat("/dev/null", &b) == 0 &&
         a.st_rdev == b.st_rdev && S_ISCHR(a.st_mode);
}

static void expect_zero_held() {
  assert(is_dev_null(0));
  int other = open("/dev/null", O_RDONLY);
  assert(other > 0); // nothing else may be given number 0
  int sock = socket(AF_UNIX, SOCK_STREAM, 0);
  assert(sock > 0);
  assert(close(sock) == 0);
  assert(close(other) == 0); // other descriptors still close
  assert(fcntl(other, F_GETFD) == -1 && errno == EBADF);
  errno = 0;
  assert(close(other) == -1 && errno == EBADF); // and still report errors
}

int main(int argc, char **argv) {
  const bool start_closed = argc > 1 && !std::strcmp(argv[1], "closed");
  if (start_closed)
    close(0); // before the guard, close(0) is an ordinary close
  assert(!start_closed || fcntl(0, F_GETFD) == -1);

  assert(reserve_stdin());
  assert(ignored_stdin_closes() == 0);
  expect_zero_held();

  assert(close(0) == 0);
  assert(ignored_stdin_closes() == 1);
  expect_zero_held();
  unsigned expected = 1;

#ifdef WITH_FAKE_LIB
  for (int i = 0; i < 8; ++i) // the eight-channel sweep
    fake_imp_destroy_missing_channel();
  expected += 8;
  assert(ignored_stdin_closes() == expected);
  expect_zero_held();
#endif
  std::printf("stdin guard: %u stray closes ignored\n", expected);
  return 0;
}
