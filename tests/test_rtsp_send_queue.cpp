// Host test for the RTSP connection send queue: byte order under partial
// writes, batching, limits, errors and memory release.
// Build and run:
//   c++ -std=c++20 -Wall -Wextra -Werror -Isrc tests/test_rtsp_send_queue.cpp
//       -o /tmp/test_rtsp_send_queue
//   /tmp/test_rtsp_send_queue

#include "network/rtsp/SendQueue.hpp"

#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

using simple_rtsp::SendQueue;
using Bytes = std::vector<uint8_t>;

namespace {

int failures = 0;

void check(bool cond, int line, const char *what) {
  if (!cond) {
    std::fprintf(stderr, "FAIL: tests/test_rtsp_send_queue.cpp:%d %s\n", line,
                 what);
    ++failures;
  }
}

#define CHECK(cond) check((cond), __LINE__, #cond)

constexpr size_t kNoLimit = 64 * 1024 * 1024;

Bytes pattern(size_t len, unsigned seed) {
  Bytes b(len);
  for (size_t i = 0; i < len; ++i)
    b[i] = static_cast<uint8_t>(seed * 7 + i * 13);
  return b;
}

void framed(Bytes &out, uint8_t channel, const Bytes &packet) {
  out.push_back('$');
  out.push_back(channel);
  out.push_back(static_cast<uint8_t>(packet.size() >> 8));
  out.push_back(static_cast<uint8_t>(packet.size() & 0xFF));
  out.insert(out.end(), packet.begin(), packet.end());
}

// Accepts a scripted number of bytes per call, or fails with -errno.
struct FakeSocket {
  Bytes received;
  size_t calls = 0;
  std::vector<long> script; // empty: take everything
  size_t next = 0;

  void expect(std::vector<long> s) {
    script = std::move(s);
    next = 0;
  }

  ssize_t operator()(const uint8_t *data, size_t len) {
    ++calls;
    long step = next < script.size() ? script[next++] : static_cast<long>(len);
    if (step < 0) {
      errno = static_cast<int>(-step);
      return -1;
    }
    size_t take = std::min(static_cast<size_t>(step), len);
    received.insert(received.end(), data, data + take);
    return static_cast<ssize_t>(take);
  }
};

void framing_and_limits() {
  SendQueue q;
  FakeSocket sock;
  Bytes packet = pattern(300, 1);
  CHECK(q.appendInterleaved(2, packet.data(), packet.size(), 608));
  CHECK(q.appendInterleaved(2, packet.data(), packet.size(), 608)); // exact
  CHECK(!q.appendInterleaved(2, packet.data(), packet.size(), 608));
  CHECK(!q.append(packet.data(), 1, 608));
  CHECK(q.size() == 608);
  CHECK(q.flushWith(sock) == SendQueue::Status::Drained);
  Bytes want;
  framed(want, 2, packet);
  framed(want, 2, packet);
  CHECK(sock.received == want);
  CHECK(sock.received[2] == 0x01 && sock.received[3] == 0x2C); // 300
  CHECK(q.flushWith(sock) == SendQueue::Status::Drained);
  CHECK(sock.calls == 1); // nothing queued, no call

  Bytes huge = pattern(0x10000, 4); // the length field is 16 bit
  CHECK(!q.appendInterleaved(0, huge.data(), huge.size(), kNoLimit));
  CHECK(q.appendInterleaved(0, huge.data(), 0xFFFF, kNoLimit));
}

// The bug: a reply written while a video packet is partly sent must come
// after that packet, not inside it.
void reply_after_partial_packet() {
  SendQueue q;
  FakeSocket sock;
  Bytes video = pattern(1212, 6);
  const std::string reply = "RTSP/1.0 200 OK\r\nCSeq: 7\r\n\r\n";
  CHECK(q.appendInterleaved(0, video.data(), video.size(), kNoLimit));
  sock.expect({500, -EAGAIN});
  CHECK(q.flushWith(sock) == SendQueue::Status::Blocked);
  CHECK(q.appendReply(reinterpret_cast<const uint8_t *>(reply.data()),
                      reply.size(), kNoLimit));
  sock.expect({});
  CHECK(q.flushWith(sock) == SendQueue::Status::Drained);
  Bytes want;
  framed(want, 0, video);
  want.insert(want.end(), reply.begin(), reply.end());
  CHECK(sock.received == want);
}

// One send() per batch, not one per packet.
void batching() {
  SendQueue q;
  FakeSocket sock;
  Bytes packet = pattern(1212, 2);
  for (int i = 0; i < 100; ++i) { // about one 1080p keyframe
    CHECK(q.appendInterleaved(0, packet.data(), packet.size(), kNoLimit));
    if (q.batchReady())
      CHECK(q.flushWith(sock) == SendQueue::Status::Drained);
  }
  CHECK(q.flushWith(sock) == SendQueue::Status::Drained);
  CHECK(sock.received.size() == 100 * (packet.size() + 4));
  CHECK(sock.calls == 4);
}

bool reply(SendQueue &q, const Bytes &b) {
  return q.appendReply(b.data(), b.size(), 4 * 1024 * 1024);
}

// A peer that sends requests and never reads may hold only a little, but a
// viewer with a video backlog still gets its replies.
void reply_limit() {
  constexpr size_t kMax = SendQueue::MAX_PENDING_REPLY_BYTES;
  const Bytes unauthorized = pattern(200, 10);
  SendQueue q;
  size_t accepted = 0;
  while (accepted < 100000 && reply(q, unauthorized))
    ++accepted;
  CHECK(accepted == kMax / unauthorized.size());

  SendQueue viewer;
  const Bytes video = pattern(1200, 11);
  while (viewer.size() < (768 + 512) * 1024)
    CHECK(viewer.appendInterleaved(0, video.data(), video.size(), kNoLimit));
  const Bytes largest = pattern(16383, 12); // RTSP_BUF_SIZE - 1
  CHECK(reply(viewer, largest));
  CHECK(reply(viewer, largest));
  CHECK(!reply(viewer, largest));
}

// Only the unsent bytes count: a partly sent reply frees its sent prefix as
// the socket takes it.
void reply_limit_follows_socket() {
  const Bytes half = pattern(SendQueue::MAX_PENDING_REPLY_BYTES / 2, 13);
  const Bytes one = pattern(1, 14);
  const Bytes video = pattern(1000, 15);
  SendQueue q;
  FakeSocket sock;
  CHECK(q.append(video.data(), video.size(), kNoLimit));
  CHECK(reply(q, half));
  CHECK(reply(q, half));
  CHECK(!reply(q, one));
  // The socket takes the video and all but one byte of the first reply.
  sock.expect({static_cast<long>(1000 + half.size() - 1), -EAGAIN});
  CHECK(q.flushWith(sock) == SendQueue::Status::Blocked);
  CHECK(q.pendingReplyBytes() == 1 + half.size());
  CHECK(reply(q, one));
  CHECK(reply(
      q, pattern(SendQueue::MAX_PENDING_REPLY_BYTES - half.size() - 2, 16)));
  CHECK(!reply(q, one));
  // The last byte of the first reply goes; its bytes stop counting.
  sock.expect({1, -EAGAIN});
  CHECK(q.flushWith(sock) == SendQueue::Status::Blocked);
  CHECK(q.pendingReplyBytes() == SendQueue::MAX_PENDING_REPLY_BYTES - 1);
  CHECK(reply(q, one));
  CHECK(
      !reply(q, pattern(SendQueue::MAX_PENDING_REPLY_BYTES - half.size(), 17)));
  q.reset();
  CHECK(q.pendingReplyBytes() == 0);
  CHECK(reply(q, half));
  CHECK(reply(q, half));
  CHECK(!reply(q, one));
}

void blocked_and_broken() {
  SendQueue q;
  FakeSocket sock;
  Bytes packet = pattern(40000, 5);
  CHECK(q.append(packet.data(), packet.size(), kNoLimit));
  CHECK(q.batchReady());
  sock.expect({-EAGAIN});
  CHECK(q.flushWith(sock) == SendQueue::Status::Blocked);
  CHECK(!q.batchReady()); // no send per packet while the socket is full
  sock.expect({1000});
  sock.calls = 0;
  CHECK(q.flushWith(sock) == SendQueue::Status::Blocked);
  CHECK(sock.calls == 1); // a short write ends the attempt
  CHECK(q.size() == packet.size() - 1000);
  sock.expect({0});
  CHECK(q.flushWith(sock) == SendQueue::Status::Blocked);
  sock.expect({-EINTR});
  CHECK(q.flushWith(sock) == SendQueue::Status::Drained);
  CHECK(sock.received == packet);
  for (int err : {EPIPE, ECONNRESET, EBADF}) {
    CHECK(q.append(packet.data(), 1, kNoLimit));
    sock.expect({-err});
    CHECK(q.flushWith(sock) == SendQueue::Status::Broken);
  }
}

// Random appends and partial flushes: the socket sees exactly the accepted
// data, in order, and the memory held follows the bytes waiting.
void random_order() {
  const int before = failures;
  for (unsigned seed = 1; seed <= 100; ++seed) {
    std::mt19937 rng(seed);
    auto pick = [&rng](unsigned n) { return static_cast<unsigned>(rng() % n); };
    SendQueue q;
    FakeSocket sock;
    Bytes want;
    const size_t limit = 20000 + pick(300000);
    for (int step = 0; step < 2000 && failures == before; ++step) {
      if (pick(10) < 6) {
        Bytes p = pattern(1 + pick(1500), seed + static_cast<unsigned>(step));
        const uint8_t channel = static_cast<uint8_t>(pick(4));
        const bool fits = q.size() + p.size() + 4 <= limit;
        CHECK(q.appendInterleaved(channel, p.data(), p.size(), limit) == fits);
        if (fits)
          framed(want, channel, p);
      } else {
        sock.expect({pick(4) ? static_cast<long>(pick(4000)) : -EAGAIN,
                     static_cast<long>(pick(40000)), -EAGAIN});
        CHECK(q.flushWith(sock) != SendQueue::Status::Broken);
      }
      CHECK(q.capacity() <= q.size() + 3 * SendQueue::CHUNK_BYTES);
    }
    sock.expect({});
    CHECK(q.flushWith(sock) == SendQueue::Status::Drained);
    CHECK(sock.received == want);
    if (failures != before) {
      std::fprintf(stderr, "  seed %u\n", seed);
      return;
    }
  }
}

void memory_release() {
  SendQueue q;
  FakeSocket sock;
  Bytes big = pattern(SendQueue::CHUNK_BYTES * 16, 8);
  CHECK(q.append(big.data(), big.size(), kNoLimit));
  CHECK(q.capacity() >= big.size());
  CHECK(q.flushWith(sock) == SendQueue::Status::Drained);
  CHECK(q.capacity() == SendQueue::CHUNK_BYTES); // one kept for reuse
  q.reset();
  CHECK(q.capacity() == 0);
}

// A real non-blocking socket with a small buffer and a reader that lags.
void real_socket() {
  int fds[2];
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
  int sndbuf = 4096;
  CHECK(setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf)) ==
        0);
  CHECK(fcntl(fds[0], F_SETFL, O_NONBLOCK) == 0);
  CHECK(fcntl(fds[1], F_SETFL, O_NONBLOCK) == 0);
  SendQueue q;
  Bytes want, got;
  size_t blocked = 0;
  auto drain = [&](size_t max) {
    uint8_t buf[8192];
    ssize_t n = read(fds[1], buf, std::min(max, sizeof(buf)));
    if (n > 0)
      got.insert(got.end(), buf, buf + n);
  };
  for (unsigned i = 0; i < 3000; ++i) {
    Bytes p = pattern(1212, i);
    CHECK(q.appendInterleaved(0, p.data(), p.size(), kNoLimit));
    framed(want, 0, p);
    if (q.batchReady() || i % 25 == 0)
      blocked += q.flush(fds[0]) == SendQueue::Status::Blocked;
    if (i % 3 == 0)
      drain(3000);
  }
  for (int spins = 0; got.size() < want.size() && spins < 1000000; ++spins) {
    CHECK(q.flush(fds[0]) != SendQueue::Status::Broken);
    drain(8192);
  }
  CHECK(blocked > 0);
  CHECK(got == want);
  close(fds[1]); // the peer goes away: reported, and no SIGPIPE
  CHECK(q.append(want.data(), 100, kNoLimit));
  CHECK(q.flush(fds[0]) == SendQueue::Status::Broken);
  close(fds[0]);
}

} // namespace

int main() {
  framing_and_limits();
  reply_after_partial_packet();
  batching();
  reply_limit();
  reply_limit_follows_socket();
  blocked_and_broken();
  random_order();
  memory_release();
  real_socket();
  if (failures) {
    std::fprintf(stderr, "%d check(s) failed\n", failures);
    return 1;
  }
  std::puts("PASS: RTSP send queue order, batching, limits and memory");
  return 0;
}
