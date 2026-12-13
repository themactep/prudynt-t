// Host test for addrSameHost() in RtspAddr.hpp. run_host_tests.sh builds it
// once as is and once with -DRTSP_IPV6.

#include "network/rtsp/RtspAddr.hpp"

#include <arpa/inet.h>
#include <cstdio>

using namespace simple_rtsp;

namespace {

int failures = 0;

void check(bool cond, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL: tests/test_rtsp_addr.cpp:%d\n", line);
    ++failures;
  }
}

#define CHECK(cond) check((cond), __LINE__)

SockAddr make(const char *ip, uint16_t port) {
  SockAddr a;
  initAnyAddr(a, port);
#ifdef RTSP_IPV6
  inet_pton(AF_INET6, ip, &a.sin6_addr);
#else
  inet_pton(AF_INET, ip, &a.sin_addr);
#endif
  return a;
}

} // namespace

int main() {
#ifdef RTSP_IPV6
  const char *client = "2001:db8::10", *other = "2001:db8::11";
#else
  const char *client = "192.0.2.10", *other = "192.0.2.11";
#endif
  // The backchannel drain takes a datagram only from the client that set up
  // the session, so the same host on any port matches and a different host
  // never does, whatever port it sends from.
  CHECK(addrSameHost(make(client, 5000), make(client, 5000)));
  CHECK(addrSameHost(make(client, 5000), make(client, 40000)));
  CHECK(!addrSameHost(make(client, 5000), make(other, 5000)));
  CHECK(!addrSameHost(make(client, 5000), make(other, 40000)));

  if (failures == 0)
    std::printf("PASS: addrSameHost compares the address and not the port\n");
  return failures ? 1 : 0;
}
