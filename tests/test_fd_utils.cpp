#include "util/FdUtils.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

int failures = 0;

void check(bool cond, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL: tests/test_fd_utils.cpp:%d\n", line);
    ++failures;
  }
}

#define CHECK(cond) check((cond), __LINE__)

bool hasCloexec(int fd) {
  int flags = ::fcntl(fd, F_GETFD);
  return flags >= 0 && (flags & FD_CLOEXEC) != 0;
}

} // namespace

int main() {
  int csock = FdUtils::socketCloexec(AF_INET, SOCK_STREAM, 0);
  CHECK(csock >= 0);
  CHECK(hasCloexec(csock));
  ::close(csock);

  int raw_sock = ::socket(AF_INET, SOCK_STREAM, 0);
  CHECK(raw_sock >= 0);
  CHECK(!hasCloexec(raw_sock));
  FdUtils::setCloexec(raw_sock);
  CHECK(hasCloexec(raw_sock));
  ::close(raw_sock);

  // Open a listening socket and a file descriptor without FD_CLOEXEC to
  // simulate descriptors opened by external libraries before runScript.
  int leaked_sock = ::socket(AF_INET, SOCK_STREAM, 0);
  CHECK(leaked_sock >= 3);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  CHECK(::bind(leaked_sock, reinterpret_cast<sockaddr *>(&addr),
               sizeof(addr)) == 0);
  CHECK(::listen(leaked_sock, 1) == 0);

  int leaked_file = ::open("/dev/null", O_RDONLY);
  CHECK(leaked_file >= 3);

  char dir_tpl[] = "/tmp/prudynt-fd-test-XXXXXX";
  char *dir = ::mkdtemp(dir_tpl);
  CHECK(dir != nullptr);

  char script_path[256];
  char arg_file[256];
  char marker_file[256];
  std::snprintf(script_path, sizeof(script_path), "%s/probe.sh", dir);
  std::snprintf(arg_file, sizeof(arg_file), "%s/arg.txt", dir);
  std::snprintf(marker_file, sizeof(marker_file), "%s/injected", dir);

  FILE *f = std::fopen(script_path, "w");
  CHECK(f != nullptr);
  if (f) {
    std::fprintf(f,
                 "#!/bin/sh\n"
                 "if (: <&%d) 2>/dev/null; then exit 10; fi\n"
                 "if (: <&%d) 2>/dev/null; then exit 11; fi\n"
                 "printf '%%s' \"$1\" >\"%s\"\n"
                 "exit 0\n",
                 leaked_sock, leaked_file, arg_file);
    std::fclose(f);
  }
  CHECK(::chmod(script_path, 0755) == 0);

  char tricky_arg[320];
  std::snprintf(tricky_arg, sizeof(tricky_arg), "start;touch %s", marker_file);
  CHECK(FdUtils::runScript(script_path, tricky_arg) == 0);
  CHECK(::access(marker_file, F_OK) != 0);

  char injected_path[540];
  std::snprintf(injected_path, sizeof(injected_path), "%s;touch %s",
                script_path, marker_file);
  CHECK(FdUtils::runScript(injected_path, "start") == 127);
  CHECK(::access(marker_file, F_OK) != 0);

  char got[320] = {};
  FILE *af = std::fopen(arg_file, "r");
  CHECK(af != nullptr);
  if (af) {
    size_t n = std::fread(got, 1, sizeof(got) - 1, af);
    got[n] = '\0';
    std::fclose(af);
  }
  CHECK(std::strcmp(got, tricky_arg) == 0);

  f = std::fopen(script_path, "w");
  CHECK(f != nullptr);
  if (f) {
    std::fprintf(f, "#!/bin/sh\nexit 42\n");
    std::fclose(f);
  }
  CHECK(FdUtils::runScript(script_path, "stop") == 42);
  CHECK(FdUtils::runScript("/nonexistent/motion-script", "start") == 127);
  CHECK(FdUtils::runScript(nullptr, "start") == -1);
  CHECK(FdUtils::runScript("", "start") == -1);

  ::unlink(script_path);
  ::unlink(arg_file);
  ::unlink(marker_file);
  ::rmdir(dir);
  ::close(leaked_file);
  ::close(leaked_sock);

  if (failures)
    return 1;
  std::printf("PASS: FdUtils sets FD_CLOEXEC and closes child descriptors\n");
  return 0;
}
