// musl/uclibc may need this for MSG_NOSIGNAL, strncasecmp
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "network/rtsp/RtspServer.hpp"
#include "network/rtsp/RtpPacketizer.hpp"
#include "network/rtsp/RtspAddr.hpp"
#include "network/rtsp/RtspDigest.hpp"
#include "network/rtsp/SdpGenerator.hpp"
#include "network/rtsp/RtspUtils.hpp"
#include "util/Logger.hpp"
#include "util/heap.hpp"
#include "stream/globals.hpp"
#include "audio/IMPBackchannel.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <sys/stat.h>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <time.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <arpa/inet.h>
#include <netinet/tcp.h>

#undef MODULE
#define MODULE "SIMPLE-RTSP"

// Send-queue watermark for whole-NAL drops (see sendVideoNal): when a
// client's pending TCP bytes exceed this, non-keyframes are dropped whole
// instead of risking a mid-NAL abort that corrupts the bitstream.  Roughly
// 1.5s of a 4Mbps stream.  The hard queue cap below (4MB) is only a
// dead-client memory guard; a live client never reaches it because
// non-keyframes are dropped first.
constexpr size_t SEND_QUEUE_HIGH_WATERMARK = 768 * 1024;
constexpr size_t SEND_QUEUE_LOW_WATERMARK = SEND_QUEUE_HIGH_WATERMARK / 2;
constexpr size_t SEND_QUEUE_HARD_CAP = 4 * 1024 * 1024;
// std::vector::clear() keeps the capacity, and Session objects are pooled in
// sessions_ and never destroyed, so a queue that once grew to the watermark
// (+ one IDR, rounded up by vector growth to 1-2 MB) pinned that memory for
// the life of the process.  Give it back once the queue is empty again.
constexpr size_t SEND_QUEUE_KEEP_CAPACITY = 128 * 1024;

static inline void releaseSendQueue(std::vector<uint8_t> &q) {
    std::vector<uint8_t>().swap(q);
}

// A repeated SETUP for the same track replaces the transport sockets.  The
// old ones must be closed first: keeping them open leaked two descriptors per
// SETUP until the process ran out.
static inline void closeFdIfOpen(int &fd) {
    if (fd >= 0) {
        close(fd);
        fd = -1;
    }
}

// Per-client tap bounds.  The element count is a coarse safety net; the byte
// bound is what actually caps RSS, since one IDR can dwarf a frame count.  The
// byte bound evicts older whole frames and always keeps the newest frame.
constexpr size_t VIDEO_TAP_MAX_BYTES = 256 * 1024;
constexpr size_t AUDIO_TAP_MAX_BYTES = 64 * 1024;

namespace simple_rtsp {

// Realm advertised in Basic and Digest challenges.
static constexpr const char kRealm[] = "thingino";

// Hex-encoded random bytes from /dev/urandom (fallback: rand()).
static std::string randomHex(size_t bytes) {
    uint8_t buf[64];
    if (bytes > sizeof(buf)) bytes = sizeof(buf);
    FILE *f = fopen("/dev/urandom", "rb");
    if (f) {
        if (fread(buf, 1, bytes, f) != bytes)
            for (size_t i = 0; i < bytes; i++)
                buf[i] = static_cast<uint8_t>(rand());
        fclose(f);
    } else {
        for (size_t i = 0; i < bytes; i++)
            buf[i] = static_cast<uint8_t>(rand());
    }
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes * 2);
    for (size_t i = 0; i < bytes; i++) {
        out += kHex[buf[i] >> 4];
        out += kHex[buf[i] & 0x0f];
    }
    return out;
}

// Signed step between two 32-bit RTP timestamps.  The subtraction is unsigned
// (modulo 2^32), so a step across the wrap stays small; the int32_t cast makes
// it signed and the int64_t return keeps comparisons against unsigned limits
// signed.  Do not widen the operands first: that turns a wrap into ~-2^32.
static int64_t rtpTsDelta(uint32_t a, uint32_t b) {
    return static_cast<int32_t>(a - b);
}

// Next RTP timestamp after last_ts, given new_ts derived from the source clock.
// The source can change its time base under a running session (the encoder is
// recreated by a video restart, the audio input by a mic restart). A jump that
// the real time elapsed since last_ts does not explain is absorbed into the
// session anchor (anchorShiftUs), so the RTP clock keeps following real time
// instead of replaying the jump in capped steps that clients render as a
// freeze. A jump that matches the elapsed time is a real gap and is kept.
static uint32_t followSourceClock(uint32_t new_ts, uint32_t last_ts, int rate,
                                  int64_t elapsedUs, int64_t &anchorShiftUs) {
    static const int64_t kSlackUs = 500000;
    anchorShiftUs = 0;
    int64_t diff = rtpTsDelta(new_ts, last_ts);
    int64_t jumpUs = diff * 1000000LL / rate;
    if (elapsedUs >= 0 &&
        (jumpUs > elapsedUs + kSlackUs || jumpUs < -kSlackUs)) {
        anchorShiftUs = jumpUs - elapsedUs;
        int64_t step = elapsedUs * rate / 1000000LL;
        return last_ts + static_cast<uint32_t>(step > 0 ? step : 1);
    }
    if (diff <= 0)
        return last_ts + 1;
    return new_ts;
}

// Crash handler + Session moved to headers

// Static helpers moved to RtspUtils.hpp

// ===========================================================================
// RtspServer implementation
// ===========================================================================

RtspServer::RtspServer() {
    // seed SSRCs
    srand(static_cast<unsigned>(time(nullptr)));
    // Per-process secret for stateless Digest nonces.
    nonceSecret_ = randomHex(16);
}

RtspServer::~RtspServer() {
    stop();
}

void RtspServer::setAuthCredentials(const std::string &user,
                                    const std::string &pass) {
    username_     = user;
    password_     = pass;
    authRequired_ = !user.empty();
}

void RtspServer::setAuthMode(AuthMode mode) { authMode_ = mode; }

// Stateless nonce: the timestamp is included so it can be validated
// without storing issued values; the MD5 turns it into an opaque token
// that clients cannot forge.
std::string RtspServer::makeNonce() const {
    char ts[32];
    snprintf(ts, sizeof(ts), "%llx",
             static_cast<unsigned long long>(time(nullptr)));
    return std::string(ts) + "-" + util::md5Hex(nonceSecret_ + ":" + ts);
}

bool RtspServer::checkNonce(const std::string &nonce, bool &stale) const {
    stale = false;
    size_t dash = nonce.rfind('-');
    if (dash == std::string::npos) return false;
    std::string ts  = nonce.substr(0, dash);
    std::string mac = nonce.substr(dash + 1);
    if (util::md5Hex(nonceSecret_ + ":" + ts) != mac) return false;

    char *endp = nullptr;
    unsigned long long issued = strtoull(ts.c_str(), &endp, 16);
    if (!endp || *endp != '\0') return false;

    time_t now = time(nullptr);
    if (issued > static_cast<unsigned long long>(now) + 5) return false;
    if (now - static_cast<time_t>(issued) > nonceTtlSeconds_) {
        stale = true;
        return false;
    }
    return true;
}

void RtspServer::setSendBufferSize(int bytes) { sendBufSize_ = bytes; }
void RtspServer::setSendTimeout(int secs)      { sendTimeoutS_ = secs; }
void RtspServer::setStreamName(const std::string &n)  { streamName_ = n; }
void RtspServer::setStreamInfo(const std::string &i)  { streamInfo_ = i; }

void RtspServer::addVideoStream(int chn, const VideoStreamConfig &config,
                                std::shared_ptr<video_stream> state) {
    videoStreams_.push_back({chn, config, std::move(state)});
}

void RtspServer::addAudioStream(int chn, const AudioStreamConfig &config,
                                std::shared_ptr<audio_stream> state) {
    audioStreams_.push_back({chn, config, std::move(state)});
}

void RtspServer::addAudioOnlyStream(const AudioStreamConfig &config,
                                    std::shared_ptr<audio_stream> state) {
    audioOnlyStreams_.push_back({config, std::move(state)});
}

void RtspServer::resetRegistrations() {
    videoStreams_.clear();
    audioStreams_.clear();
    audioOnlyStreams_.clear();
    subtitleStreams_.clear();
    backchannelFormats_.clear();
    backchannelEnabled_ = false;
}

void RtspServer::enableBackchannel() {
    // Enumerate supported formats from IMPBackchannel. The server object is
    // reused across restarts, so start from a clean list.
    backchannelFormats_.clear();
#define ADD_BC(EnumName, NameString, PayloadType, Frequency, MimeType) \
    backchannelFormats_.push_back({NameString, Frequency, PayloadType});
    X_FOREACH_BACKCHANNEL_FORMAT(ADD_BC)
#undef ADD_BC

    // Reorder per audio.backchannel_codec_order.  Clients commonly
    // pick the first compatible codec, so the first entry effectively
    // becomes the negotiated default.  Codecs missing from the list
    // keep their compile-time relative order after the listed ones.
    if (!cfg->audio.backchannel_codec_order.empty()) {
        std::vector<BackchannelConfig> ordered;
        ordered.reserve(backchannelFormats_.size());
        for (const char *want : cfg->audio.backchannel_codec_order) {
            for (auto it = backchannelFormats_.begin();
                 it != backchannelFormats_.end(); ++it) {
                if (it->codec == want) {
                    ordered.push_back(*it);
                    backchannelFormats_.erase(it);
                    break;
                }
            }
        }
        ordered.insert(ordered.end(), backchannelFormats_.begin(),
                       backchannelFormats_.end());
        backchannelFormats_ = std::move(ordered);
        LOG_INFO("Backchannel codec order overridden by config");
    }

    backchannelEnabled_ = true;
    LOG_INFO("Backchannel enabled: " << backchannelFormats_.size() << " codecs");
}

void RtspServer::addSubtitleStream(const SubtitleStreamConfig &config) {
    subtitleStreams_.push_back({config});
    LOG_INFO("Subtitle stream registered: " << config.codec
             << " pt=" << config.payloadType);
}

// -- Start / Stop -----------------------------------------------------------

bool RtspServer::start(int port) {
    port_ = port > 0 ? port : 554;

    serverFd_ = socket(kAddrFamily, SOCK_STREAM, 0);
    if (serverFd_ < 0) {
        LOG_ERROR("socket() failed: " << strerror(errno));
        return false;
    }

    int one = 1;
    setsockopt(serverFd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(serverFd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef RTSP_IPV6
    // Single-stack build: reject IPv4-mapped connections.
    setsockopt(serverFd_, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
#endif

    SockAddr addr{};
    initAnyAddr(addr, static_cast<uint16_t>(port_));

    if (bind(serverFd_, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        LOG_ERROR("bind() failed: " << strerror(errno));
        close(serverFd_);
        serverFd_ = -1;
        return false;
    }

    if (listen(serverFd_, MAX_CLIENTS) < 0) {
        LOG_ERROR("listen() failed: " << strerror(errno));
        close(serverFd_);
        serverFd_ = -1;
        return false;
    }

    setNonBlocking(serverFd_);

    running_.store(true);
    eventThread_ = std::thread(&RtspServer::eventLoop, this);

    LOG_INFO("SimpleRTSP server started on port " << port_);
    return true;
}

void RtspServer::stop() {
    running_.store(false);
    if (eventThread_.joinable()) {
        eventThread_.join();
    }
    if (serverFd_ >= 0) {
        close(serverFd_);
        serverFd_ = -1;
    }
    // Clean up sessions (taps will be unregistered by destructors)
    cleanupAllSessions();
    LOG_INFO("SimpleRTSP server stopped");
}

void *RtspServer::run(void *arg) {
    auto *self = static_cast<RtspServer *>(arg);
    self->eventLoop();
    return nullptr;
}

// -- Event loop -------------------------------------------------------------

void RtspServer::eventLoop() {
    struct pollfd fds[MAX_CLIENTS + 1];
    Session *sessionMap[MAX_CLIENTS + 1];

    LOG_INFO("Event loop started");
    while (running_.load(std::memory_order_relaxed)) {
        int nfds = 0;

        // Server socket
        fds[nfds].fd     = serverFd_;
        fds[nfds].events = POLLIN;
        sessionMap[nfds]  = nullptr;
        nfds++;

        // Client sockets
        for (auto &s : sessions_) {
            if (s && s->fd >= 0) {
                fds[nfds].fd      = s->fd;
                fds[nfds].events  = POLLIN;
                sessionMap[nfds]   = s.get();
                nfds++;
            }
        }

        // Short timeout when streams are active so we can drain taps
        bool anyPlaying = false;
        for (auto &s : sessions_) {
            if (s && s->playing) { anyPlaying = true; break; }
        }
        int timeoutMs = anyPlaying ? 10 : 1000;

        int ret = poll(fds, nfds, timeoutMs);
        if (ret < 0) {
            if (errno == EINTR) continue;
            LOG_ERROR("poll() error: " << strerror(errno));
            break;
        }

        // -- Accept new connections --------------------------------------
        if (fds[0].revents & POLLIN) {
            acceptClient();
        }

        // -- Handle client I/O -------------------------------------------
        for (int i = 1; i < nfds; i++) {
            if (fds[i].revents & (POLLIN | POLLERR | POLLHUP)) {
                Session *s = sessionMap[i];
                if (!s) continue;

                if (fds[i].revents & (POLLERR | POLLHUP)) {
                    LOG_INFO("POLLERR/POLLHUP on client fd=" << fds[i].fd
                             << " events=" << fds[i].revents);
                    closeClient(s->sessionsIndex);
                    continue;
                }

                handleRequest(s->sessionsIndex);
            }
        }

        // -- Drain taps for playing sessions -----------------------------
        for (auto &s : sessions_) {
            if (!s || !s->playing) continue;
            if (s->videoChn < 0 && !s->hasAudio && !s->audioOnly &&
                !s->backchannel && !s->hasSubtitles) continue;

            bool backpressure = false;

            // Retry any deferred RTSP response before RTP drains.
            if (s->pendingRespLen > 0) {
                ssize_t n = send(s->fd,
                                 s->pendingResp + s->pendingRespOff,
                                 s->pendingRespLen - s->pendingRespOff,
                                 MSG_NOSIGNAL);
                if (n > 0) {
                    s->pendingRespOff += static_cast<size_t>(n);
                    if (s->pendingRespOff >= s->pendingRespLen) {
                        s->pendingRespLen = 0;
                        s->pendingRespOff = 0;
                    }
                } else if (n < 0 && (errno == EPIPE || errno == ECONNRESET)) {
                    closeClient(s->sessionsIndex);
                    continue;
                }
                // EAGAIN --- will retry next cycle (non-blocking poll loop)
            }

            // Drain send queue first --- send as many queued bytes as the
            // socket accepts.
            while (s->sendQueueOff < s->sendQueue.size()) {
                ssize_t n = send(s->fd,
                                 s->sendQueue.data() + s->sendQueueOff,
                                 s->sendQueue.size() - s->sendQueueOff,
                                 MSG_DONTWAIT | MSG_NOSIGNAL);
                if (n > 0 && static_cast<size_t>(n) >=
                                 s->sendQueue.size() - s->sendQueueOff) {
                    if (s->sendQueue.capacity() > SEND_QUEUE_KEEP_CAPACITY)
                        releaseSendQueue(s->sendQueue);
                    else
                        s->sendQueue.clear();
                    s->sendQueueOff = 0;
                } else if (n > 0) {
                    s->sendQueueOff += n;
                    break; // socket full for now
                } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                    closeClient(s->sessionsIndex);
                    continue; // socket broken
                } else {
                    break; // EAGAIN --- socket full
                }
            }
            // Compact the consumed prefix once at least half is drained, to
            // bound the buffer without moving bytes on every cycle.
            if (s->sendQueueOff > 0 &&
                s->sendQueueOff * 2 >= s->sendQueue.size()) {
                s->sendQueue.erase(
                    s->sendQueue.begin(),
                    s->sendQueue.begin() + static_cast<ptrdiff_t>(s->sendQueueOff));
                s->sendQueueOff = 0;
            }

            // Track drain progress.  A session whose queue stays backed up is
            // connected but not consuming; checkSessionTimeouts reclaims it.
            // Hysteresis (clear only well below the high watermark) keeps a
            // queue hovering at the threshold from resetting the timer.
            size_t queued = s->sendQueueBytes();
            if (queued > SEND_QUEUE_HIGH_WATERMARK) {
                if (s->blockedSince == 0)
                    s->blockedSince = time(nullptr);
            } else if (queued < SEND_QUEUE_LOW_WATERMARK) {
                s->blockedSince = 0;
            }

            // Drain video tap --- up to 30 NALs per cycle.  On backpressure
            // the NAL is dropped (destructive MsgChannel::read).
            if (s->videoTap) {
                int drained = 0;
                uint32_t skipped = 0;

                // Detect congestion: if the tap queue is more than 25% full
                // this client's socket is falling behind (slow link, shrunk
                // TCP window).  Consume but skip non-keyframe NALs so the
                // backlog drains and the client can re-sync cleanly on the
                // next IDR, instead of losing keyframes to whole-frame
                // eviction in MsgChannel.  Keyframes are always delivered.
                size_t depth = s->videoTap->size();
                size_t cap   = s->videoTap->capacity();
                bool congested = (cap > 0 && depth * 4 > cap);

                // Drain up to 80 NALs per cycle. A 2304x1296 IDR frame at
                // ~100 KB produces ~85 FU-A fragments; the old limit of 30
                // required 3 poll cycles (30 ms) to flush one IDR, during which
                // P-frames piled up in the tap and were dropped. 80 fits a
                // full IDR burst in a single 10 ms drain pass.
                uint64_t evicted = 0;
                while (!backpressure && drained < 80 &&
                       s->videoTap->read(&s->videoNal, &evicted)) {
                    if (evicted != s->videoTapEvictions) {
                        s->videoTapEvictions = evicted;
                        s->videoGate.gap();
                    }
                    if (congested && !s->videoNal.is_keyframe) {
                        s->videoGate.gap();
                        skipped++;
                        continue;
                    }
                    if (!this->sendVideoNal(*s, s->videoNal)) {
                        s->videoGate.gap(); // possibly cut off mid-NAL
                        backpressure = true;
                        break;
                    }
                    drained++;
                }

                if (skipped > 0) {
                    s->congestionSkippedNals += skipped;
                    time_t now = time(nullptr);
                    if (now - s->lastCongestionWarn >= 5) {
                        LOG_WARN("ch" << s->videoChn << " RTSP queue " << depth
                                 << "/" << cap << " — congested, dropped "
                                 << s->congestionSkippedNals
                                 << " non-keyframes in last 5s");
                        s->congestionSkippedNals = 0;
                        s->lastCongestionWarn = now;
                    }
                }

                if (drained > 0) {
                    LOG_DDEBUG("video drain " << drained << " NALs, ch="
                              << s->videoChn << " seq=" << s->videoRtp.seq);
                }
            }

            // Drain audio tap --- skip if video hit backpressure
            if (!backpressure && s->audioTap) {
                int drained = 0;
                while (drained < 200 && s->audioTap->read(&s->audioFrame)) {
                    if (!this->sendAudioFrame(*s, s->audioFrame)) {
                        break;
                    }
                    drained++;
                }
                if (drained > 0)
                    LOG_DDEBUG("audio drain " << drained << " frames");
            }

            // -- Send subtitle update once per second ------------------
            if (s->hasSubtitles && s->videoChn >= 0 &&
                s->videoChn < NUM_VIDEO_CHANNELS &&
                global_video[s->videoChn] &&
                global_video[s->videoChn]->imp_encoder &&
                global_video[s->videoChn]->imp_encoder->osd) {
                time_t now = time(nullptr);
                if (now != s->lastSubtitleSent) {
                    s->lastSubtitleSent = now;
                    std::string text =
                        global_video[s->videoChn]->imp_encoder->osd
                            ->getPlaintextInfo();
                    if (!text.empty() && text != s->lastSubtitleText) {
                        s->lastSubtitleText = text;
                        this->sendSubtitleText(*s, text);
                    }
                }
            }

            // -- Receive backchannel RTP (client -> camera audio) -------
            if (s->backchannel && s->backchannelRtpSock >= 0 &&
                global_backchannel && global_backchannel->inputQueue) {
                uint8_t rtpBuf[2048];
                SockAddr fromAddr{};
                socklen_t fromLen = sizeof(fromAddr);
                ssize_t nr = recvfrom(s->backchannelRtpSock,
                                      rtpBuf, sizeof(rtpBuf), MSG_DONTWAIT,
                                      (sockaddr *)&fromAddr, &fromLen);
                // Bound the drain so a sender that keeps the socket full
                // cannot stall every other viewer, and take audio only from
                // the client that set up this session: any host that can
                // reach the port could otherwise play it on the speaker.
                // Compare the client address every pass, so a session whose
                // peer was never recorded rejects rather than accepts, and
                // skip a short datagram instead of ending the pass on it.
                int datagrams = 0;
                while (nr >= 0 && datagrams < 32) {
                    datagrams++;
                    if (nr < 12 || !addrSameHost(fromAddr, s->clientAddr)) {
                        nr = recvfrom(s->backchannelRtpSock,
                                      rtpBuf, sizeof(rtpBuf), MSG_DONTWAIT,
                                      (sockaddr *)&fromAddr, &fromLen);
                        continue;
                    }
                    // Parse RTP header: skip 12-byte header, extract payload
                    uint8_t pt = rtpBuf[1] & 0x7F;
                    size_t payloadLen = static_cast<size_t>(nr) - 12;
                    if (payloadLen > 0) {
                        // Determine format from payload type
                        IMPBackchannelFormat fmt = IMPBackchannelFormat::UNKNOWN;
                        for (const auto &bc : backchannelFormats_) {
                            if (bc.payloadType == static_cast<int>(pt)) {
                                if (bc.codec == "PCMU")
                                    fmt = IMPBackchannelFormat::PCMU;
                                else if (bc.codec == "PCMA")
                                    fmt = IMPBackchannelFormat::PCMA;
#if defined(USE_AAC) && USE_AAC
                                else if (bc.codec == "mpeg4-generic")
                                    fmt = IMPBackchannelFormat::AAC;
#endif
#if (defined(USE_AAC) && USE_AAC) || (defined(USE_OPUS) && USE_OPUS)
                                else if (bc.codec == "OPUS")
                                    fmt = IMPBackchannelFormat::OPUS;
#endif
                                break;
                            }
                        }
                        if (fmt != IMPBackchannelFormat::UNKNOWN) {
                            // For AAC, strip AU-header-length + AU-header
                            // (RFC 3640: 2 bytes + 2 bytes per AU)
                            const uint8_t *payload = rtpBuf + 12;
#if defined(USE_AAC) && USE_AAC
                            if (fmt == IMPBackchannelFormat::AAC &&
                                payloadLen >= 4) {
                                uint16_t auHeaderLen =
                                    (static_cast<uint16_t>(payload[0]) << 8) |
                                    payload[1];
                                uint16_t auHeaderBytes = auHeaderLen / 8;
                                if (auHeaderBytes >= 2 &&
                                    payloadLen >= 4u + auHeaderBytes) {
                                    payload += 2 + auHeaderBytes;
                                    payloadLen -= 2 + auHeaderBytes;
                                }
                            }
#endif
                            if (payloadLen > 0 && payloadLen < 2048) {
                                BackchannelFrame frame;
                                frame.payload.assign(payload,
                                                     payload + payloadLen);
                                frame.format = fmt;
                                frame.clientSessionId =
                                    static_cast<unsigned>(s->sessionsIndex);
                                if (!global_backchannel->inputQueue->write(
                                        std::move(frame))) {
                                    LOG_DDEBUG("Backchannel queue full, "
                                               "dropping oldest frame");
                                }
                            }
                        }
                    }
                    // Check for more packets
                    nr = recvfrom(s->backchannelRtpSock,
                                  rtpBuf, sizeof(rtpBuf), MSG_DONTWAIT,
                                  (sockaddr *)&fromAddr, &fromLen);
                }
            }
        }

        // -- RTCP Sender Report every 5s ----------------------------------
        static time_t lastRtcpSr = 0;
        time_t nowT = time(nullptr);
        if (nowT - lastRtcpSr >= 5) {
            lastRtcpSr = nowT;
            for (auto &ss : sessions_) {
                if (ss && ss->playing) sendRtcpSr(*ss);
            }
        }

        // -- Session timeouts --------------------------------------------
        checkSessionTimeouts();
    }

    cleanupAllSessions();
    LOG_INFO("Event loop ended");
}

// -- Accept -----------------------------------------------------------------

void RtspServer::acceptClient() {
    SockAddr addr{};
    socklen_t addrLen = sizeof(addr);
    int fd = accept(serverFd_, (struct sockaddr *)&addr, &addrLen);
    if (fd < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            LOG_ERROR("accept() failed: " << strerror(errno));
        return;
    }

    char ipStr[kAddrStrLen] = "unknown";
    addrToStr(addr, ipStr, sizeof(ipStr));
    uint16_t port = addrPort(addr);

    // Find a free session slot
    int slot = -1;
    for (size_t i = 0; i < sessions_.size(); i++) {
        if (!sessions_[i] || sessions_[i]->fd < 0) {
            slot = static_cast<int>(i);
            break;
        }
    }
    if (slot < 0 && sessions_.size() < MAX_CLIENTS) {
        slot = static_cast<int>(sessions_.size());
        sessions_.resize(slot + 1);
    }
    if (slot < 0) {
        LOG_WARN("Max clients reached, rejecting " << ipStr);
        close(fd);
        return;
    }

    setNonBlocking(fd);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    if (!sessions_[slot])
        sessions_[slot] = std::make_unique<Session>();

    auto &s = sessions_[slot];
    s->fd = fd;
    s->sessionsIndex = slot;
    s->readOff = 0;
    s->playing = false;
    s->startAnchor = {0, 0};
    s->videoStartAnchorUs = -1;
    s->lastFrameRtpTs = 0;
    s->hasFrameRtpTs = false;
    s->hasAudioRtpTs = false;
    s->hasSubtitles = false;
    s->subtitleTcp = false;
    s->lastSubtitleSent = 0;
    s->lastSubtitleText.clear();
    s->subtitleSetupUrl[0] = '\0';
    s->videoChn = -1;
    s->hasAudio = false;
    s->audioOnly = false;
    s->backchannel = false;
    s->backchannelPayloadType = -1;
    s->backchannelInterleavedRtp = 0;
    s->backchannelInterleavedRtcp = 1;
    s->sessionId[0] = '\0';
    s->lastActivity = time(nullptr);
    s->blockedSince = 0;
    s->authenticated = false;
    s->videoRtp = RtpState{};
    s->audioRtp = RtpState{};
    s->videoRtp.ssrc = static_cast<uint32_t>(rand());
    s->audioRtp.ssrc = static_cast<uint32_t>(rand());
    s->videoRtp.seq = static_cast<uint16_t>(rand());
    s->audioRtp.seq = static_cast<uint16_t>(rand());
    s->subtitleRtp = RtpState{};
    s->subtitleRtp.timestamp = 90000;  // start at 1s
    s->subtitleRtp.ssrc = static_cast<uint32_t>(rand());
    s->subtitleRtp.seq = static_cast<uint16_t>(rand());
    s->videoRtp.timestamp = 0;
    s->audioRtp.timestamp = 0;
    s->pendingRespLen = 0;
    s->pendingRespOff = 0;

    // Reset RTCP SR / NTP anchor state so a reused Session slot
    // does not carry stale clock references from a prior connection.
    s->lastVideoTsUs = -1;
    s->lastAudioTsUs = -1;
    s->ntpAnchor = 0;
    s->ntpAnchorMonoUs = -1;

    s->clientAddr = addr;

    LOG_INFO("Client connected: " << ipStr << ":" << port);
}

// -- Close ------------------------------------------------------------------

void RtspServer::closeClient(int idx) {
    if (idx < 0 || idx >= static_cast<int>(sessions_.size())) return;
    auto &s = sessions_[idx];
    if (!s) return;
    LOG_INFO("Closing client session " << s->sessionId
             << " fd=" << s->fd
             << " playing=" << s->playing);

    // Decrement active player counts
    if (s->playing) {
        if (s->videoChn >= 0 && s->videoChn < NUM_VIDEO_CHANNELS) {
            activePlayers_[s->videoChn]--;
            if (activePlayers_[s->videoChn] <= 0)
                activePlayers_[s->videoChn] = 0;
            video_consumer_remove(s->videoChn);
        }
        if (s->hasAudio) {
            activeAudioPlayers_--;
            if (activeAudioPlayers_ <= 0)
                activeAudioPlayers_ = 0;
            audio_consumer_remove();
        }
    }

    // Unregister taps
    if (s->videoTapId != 0 && s->videoChn >= 0) {
        unregister_video_tap(s->videoChn, s->videoTapId);
        s->videoTapId = 0;
    }
    if (s->audioTapId != 0 && global_audio[0]) {
        unregister_audio_tap(0, s->audioTapId);
        s->audioTapId = 0;
    }
    s->videoTap.reset();
    s->audioTap.reset();

    // Close backchannel receive socket.
    // Only decrement is_sending if this session actually incremented it
    // (activated via PLAY or RECORD).  A session that only SETUP the
    // backchannel and disconnected must not drive the count negative,
    // which would permanently block future activations.
    if (s->backchannelActive && global_backchannel) {
        int prev = global_backchannel->is_sending.fetch_sub(1, std::memory_order_acq_rel);
        if (prev <= 1) {
            BackchannelFrame stop{};
            stop.isShutdownSentinel = true;
            global_backchannel->inputQueue->write(stop);
            // Wake the worker so it processes the sentinel even though
            // is_sending just dropped to 0.
            global_backchannel->should_grab_frames.notify_one();
        }
        s->backchannelActive = false;
    }
    s->backchannel = false;
    if (s->backchannelRtpSock >= 0) {
        close(s->backchannelRtpSock);
        s->backchannelRtpSock = -1;
    }

    if (s->fd >= 0) {
        close(s->fd);
        s->fd = -1;
    }
    // Close UDP sockets if allocated
    if (s->videoRtpSock   >= 0) { close(s->videoRtpSock);   s->videoRtpSock   = -1; }
    if (s->videoRtcpSock  >= 0) { close(s->videoRtcpSock);  s->videoRtcpSock  = -1; }
    if (s->audioRtpSock   >= 0) { close(s->audioRtpSock);   s->audioRtpSock   = -1; }
    if (s->audioRtcpSock  >= 0) { close(s->audioRtcpSock);  s->audioRtcpSock  = -1; }
    if (s->subtitleRtpSock   >= 0) { close(s->subtitleRtpSock);   s->subtitleRtpSock   = -1; }
    if (s->subtitleRtcpSock  >= 0) { close(s->subtitleRtcpSock);  s->subtitleRtcpSock  = -1; }
    s->hasSubtitles = false;
    s->sessionsIndex = -1;
    s->playing = false;
    releaseSendQueue(s->sendQueue);
    s->sendQueueOff = 0;
    s->pendingRespLen = 0;
    s->pendingRespOff = 0;
    release_free_heap();
}

void RtspServer::cleanupAllSessions() {
    for (size_t i = 0; i < sessions_.size(); i++)
        closeClient(static_cast<int>(i));
    sessions_.clear();
}

// base64Decode moved to RtspUtils.hpp

// -- Authentication check ---------------------------------------------------

bool RtspServer::checkAuth(Session &s, const char *headers, const char *method,
                           std::string &challenge) {
    const bool useDigest = (authMode_ == AuthMode::DIGEST ||
                            authMode_ == AuthMode::BOTH);
    const bool useBasic  = (authMode_ == AuthMode::BASIC ||
                           authMode_ == AuthMode::BOTH);

    auto setChallenge = [&](bool stale) {
        challenge.clear();
        if (useDigest) {
            challenge += "WWW-Authenticate: Digest realm=\"";
            challenge += kRealm;
            challenge += "\", nonce=\"";
            challenge += makeNonce();
            challenge += "\", qop=\"auth\", algorithm=MD5";
            if (stale) challenge += ", stale=true";
            challenge += "\r\n";
        }
        if (useBasic) {
            challenge += "WWW-Authenticate: Basic realm=\"";
            challenge += kRealm;
            challenge += "\"\r\n";
        }
    };

    if (!authRequired_) return true;
    if (s.authenticated) return true;
    if (!headers) {
        setChallenge(false);
        return false;
    }

    const char *auth = stristr(headers, "Authorization:");
    if (!auth) {
        setChallenge(false);
        return false;
    }

    // Skip past "Authorization:" and whitespace
    auth += 14;
    while (*auth == ' ' || *auth == '\t') auth++;

    // -- Digest ---------------------------------------------------------
    if (useDigest && strncasecmp(auth, "Digest", 6) == 0) {
        const char *params = auth + 6;
        while (*params == ' ' || *params == '\t') params++;
        const char *end = params;
        while (*end && *end != '\r' && *end != '\n') end++;
        std::string paramStr(params, static_cast<size_t>(end - params));

        DigestCredentials c;
        if (!parseDigestParameters(paramStr.c_str(), c) ||
            c.username.empty() || c.response.empty()) {
            setChallenge(false);
            return false;
        }
        if (!c.algorithm.empty() && !iequals(c.algorithm, "MD5")) {
            LOG_WARN("RTSP digest: unsupported algorithm \"" << c.algorithm
                     << "\"");
            setChallenge(false);
            return false;
        }

        bool stale = false;
        if (!checkNonce(c.nonce, stale)) {
            setChallenge(stale);
            return false;
        }
        if (c.username != username_) {
            LOG_WARN("RTSP authentication failed for user \"" << c.username
                     << "\"");
            setChallenge(false);
            return false;
        }

        std::string expected;
        if (!c.qop.empty()) {
            if (c.nc.empty() || c.cnonce.empty()) {
                setChallenge(false);
                return false;
            }
            expected = digestResponse(c.username, kRealm, password_, method,
                                      c.uri, c.nonce, c.nc, c.cnonce, c.qop);
        } else {
            expected = digestResponse(c.username, kRealm, password_, method,
                                      c.uri, c.nonce, "", "", "");
        }

        if (expected == c.response) {
            s.authenticated = true;
            LOG_INFO("RTSP digest authentication successful for "
                     << c.username);
            return true;
        }

        LOG_WARN("RTSP digest authentication failed for user \""
                 << c.username << "\"");
        setChallenge(false);
        return false;
    }

    // -- Basic (legacy) --------------------------------------------------
    if (useBasic && strncasecmp(auth, "Basic", 5) == 0) {
        auth += 5;
        while (*auth == ' ' || *auth == '\t') auth++;

        // Extract the base64 credential string (up to \r or \n)
        const char *end = auth;
        while (*end && *end != '\r' && *end != '\n') end++;

        std::string decoded =
            base64Decode(auth, static_cast<size_t>(end - auth));

        // Expect "username:password"
        size_t colon = decoded.find(':');
        if (colon == std::string::npos) {
            setChallenge(false);
            return false;
        }

        std::string user = decoded.substr(0, colon);
        std::string pass = decoded.substr(colon + 1);

        if (user == username_ && pass == password_) {
            s.authenticated = true;
            LOG_INFO("RTSP authentication successful for " << user);
            return true;
        }

        LOG_WARN("RTSP authentication failed for user \"" << user << "\"");
        setChallenge(false);
        return false;
    }

    setChallenge(false);
    return false;
}

// -- Request handling -------------------------------------------------------

void RtspServer::handleRequest(int idx) {
    auto &s = sessions_[idx];
    if (!s || s->fd < 0) return;

    char tmp[RTSP_BUF_SIZE];
    ssize_t n = recv(s->fd, tmp, sizeof(tmp) - 1, 0);
    if (n <= 0) {
        if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
            LOG_DEBUG("Client disconnected (fd=" << s->fd << ")");
            closeClient(idx);
        }
        return;
    }
    s->lastActivity = time(nullptr);

    // Append to read buffer
    bool appendRead = true;
    if (s->readOff + n >= RTSP_BUF_SIZE) {
        char remoteIp[64] = "unknown";
        addrToStr(s->clientAddr, remoteIp, sizeof(remoteIp));
        int remotePort = addrPort(s->clientAddr);

        // Dump the full accumulated buffer + new data for offline diagnosis.
        const char *dumpBase = cfg ? cfg->general.debug_dump_path : nullptr;
        bool dumped = false;
        if (dumpBase && dumpBase[0] != '\0') {
            char cameraIp[64] = "unknown";
            {
                SockAddr localAddr{};
                socklen_t addrLen = sizeof(localAddr);
                if (getsockname(s->fd,
                                reinterpret_cast<sockaddr *>(&localAddr),
                                &addrLen) == 0) {
                    addrToStr(localAddr, cameraIp, sizeof(cameraIp));
                }
            }

            char camDir[384];
            snprintf(camDir, sizeof(camDir), "%s/%s", dumpBase, cameraIp);
            ::mkdir(dumpBase, 0755);
            ::mkdir(camDir, 0755);

            if (access(camDir, W_OK) == 0) {
                char path[512];
                time_t now = time(nullptr);
                struct tm tm;
                localtime_r(&now, &tm);
                snprintf(path, sizeof(path),
                         "%s/overflow-%04d%02d%02d-%02d%02d%02d-%s-%d.bin",
                         camDir,
                         tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                         tm.tm_hour, tm.tm_min, tm.tm_sec,
                         remoteIp, remotePort);
                FILE *f = fopen(path, "wb");
                if (f) {
                    fwrite(s->readBuf, 1,
                           static_cast<size_t>(s->readOff), f);
                    fwrite(tmp, 1, static_cast<size_t>(n), f);
                    fclose(f);
                    dumped = true;
                }
            }
        }

        // Salvage the last complete RTSP request from the overflow so the
        // keepalive still gets handled.  Scan tmp (the most recent data)
        // backwards for \r\n\r\n and keep just that request.
        char *reqEnd = nullptr;
        for (char *p = tmp + n - 4; p >= tmp; p--) {
            if (p[0] == '\r' && p[1] == '\n' &&
                p[2] == '\r' && p[3] == '\n') {
                reqEnd = p + 4;
                break;
            }
        }
        if (reqEnd) {
            // Find the start of this request: byte after previous \r\n\r\n
            char *reqStart = tmp;
            for (char *p = reqEnd - 5; p >= tmp; p--) {
                if (p[0] == '\r' && p[1] == '\n' &&
                    p[2] == '\r' && p[3] == '\n') {
                    reqStart = p + 4;
                    break;
                }
            }
            size_t keepLen = static_cast<size_t>(reqEnd - reqStart);
            size_t trailing  = static_cast<size_t>(tmp + n - reqEnd);
            size_t totalKeep = keepLen + trailing;
            if (totalKeep > 0 && totalKeep < RTSP_BUF_SIZE) {
                memcpy(s->readBuf, reqStart, totalKeep);
                s->readOff = static_cast<int>(totalKeep);
                s->readBuf[s->readOff] = '\0';
            } else {
                s->readOff = 0;
            }
        } else {
            s->readOff = 0;
        }

        LOG_WARN("Request too large (" << s->readOff + n
                 << " bytes) from " << remoteIp << ":"
                 << remotePort << (dumped ? ", dumped" : "")
                 << (s->readOff > 0 ? ", salvaged last request" : ""));

        // The salvaged request may already fill the buffer.  Appending the
        // read again here wrote past readBuf (heap overwrite); the salvage
        // above already includes the trailing bytes of this read.
        appendRead = false;
    }
    if (appendRead) {
        memcpy(s->readBuf + s->readOff, tmp, static_cast<size_t>(n));
        s->readOff += static_cast<int>(n);
        s->readBuf[s->readOff] = '\0';
    }

    // Strip all consecutive interleaved data frames prefixed with '$'
    while (s->readOff > 0 && s->readBuf[0] == '$') {
        if (s->readOff < 4) return; // incomplete header --- wait for more
        uint16_t frameLen = (static_cast<uint8_t>(s->readBuf[2]) << 8)
                          |  static_cast<uint8_t>(s->readBuf[3]);
        size_t total = 4 + frameLen;
        if (static_cast<size_t>(s->readOff) < total) return; // incomplete

        // Capture backchannel audio from TCP interleaved frames
        if (s->backchannel && backchannelEnabled_ &&
            s->readBuf[1] == s->backchannelInterleavedRtp &&
            global_backchannel && global_backchannel->inputQueue &&
            frameLen >= 12) {
            const uint8_t *rtp = (const uint8_t *)s->readBuf + 4;
            uint8_t pt = rtp[1] & 0x7F;
            size_t payloadLen = frameLen - 12;
            IMPBackchannelFormat fmt = IMPBackchannelFormat::UNKNOWN;
            for (const auto &bc : backchannelFormats_) {
                if (bc.payloadType == static_cast<int>(pt)) {
                    if (bc.codec == "PCMU") fmt = IMPBackchannelFormat::PCMU;
                    else if (bc.codec == "PCMA") fmt = IMPBackchannelFormat::PCMA;
#if defined(USE_AAC) && USE_AAC
                    else if (bc.codec == "mpeg4-generic") fmt = IMPBackchannelFormat::AAC;
#endif
#if (defined(USE_AAC) && USE_AAC) || (defined(USE_OPUS) && USE_OPUS)
                    else if (bc.codec == "OPUS") fmt = IMPBackchannelFormat::OPUS;
#endif
                    break;
                }
            }
            if (fmt != IMPBackchannelFormat::UNKNOWN && payloadLen > 0) {
                BackchannelFrame frame;
                frame.payload.assign(rtp + 12, rtp + 12 + payloadLen);
                frame.format = fmt;
                frame.clientSessionId = static_cast<unsigned>(s->sessionsIndex);
                global_backchannel->inputQueue->write(std::move(frame));
            }
        }

        s->readOff -= static_cast<int>(total);
        memmove(s->readBuf, s->readBuf + total, static_cast<size_t>(s->readOff));
        s->readBuf[s->readOff] = '\0';
    }
    if (s->readOff == 0) return; // nothing left to parse

    // Check for complete request (ends with \r\n\r\n).
    // Use a NUL-safe scan --- strstr() stops at the first 0x00 byte,
    // which breaks when buggy clients (LibVLC 2.0.3 / LIVE555) send
    // raw RTCP on the control socket (RTCP is full of NULs).
    //
    // The \r\n\r\n pattern can appear inside RTCP data by coincidence.
    // We loop: find the next candidate, try to parse it as RTSP, and
    // skip it if the parse fails.
    char *end = nullptr;
    // Length of the terminator that produced `end`: 4 for \r\n\r\n, 2 for
    // \n\n.  Using a fixed 4 for both overshoots a \n\n terminator by two
    // bytes, which can drive readOff negative when the candidate sits at the
    // start of the buffer ("XY\n\n") and then memmove a huge size_t length.
    int termLen = 4;
    char methodStr[64]{}, uri[256]{}, version[64]{};
    int parsed = 0;

    while (s->readOff >= 4) {
        // Find next \r\n\r\n or \n\n boundary
        end = nullptr;
        termLen = 4;
        for (int i = 0; i <= s->readOff - 4; i++) {
            if (memcmp(s->readBuf + i, "\r\n\r\n", 4) == 0) {
                end = s->readBuf + i;
                break;
            }
        }
        if (!end) {
            for (int i = 0; i <= s->readOff - 2; i++) {
                if (memcmp(s->readBuf + i, "\n\n", 2) == 0) {
                    end = s->readBuf + i;
                    termLen = 2;
                    break;
                }
            }
        }
        if (!end) return; // no complete request in buffer

        // Find the start of the candidate request
        char *reqStart = s->readBuf;
        for (char *p = end - 5; p >= s->readBuf; p--) {
            if (memcmp(p, "\r\n\r\n", 4) == 0) {
                reqStart = p + 4;
                break;
            }
        }

        // Try to parse the request line --- reject if it doesn't look
        // like RTSP (garbage bytes coincidentally matching \r\n\r\n).
        parsed = sscanf(reqStart, "%63s %255s %63s", methodStr, uri, version);
        if (parsed >= 2) {
            Method m = parseMethod(methodStr);
            bool isResponse = (strncmp(methodStr, "RTSP/", 5) == 0);
            if (m != Method::UNKNOWN || isResponse) {
                // Valid request (or echoed response) --- accept.
                // Strip garbage before reqStart.
                if (reqStart > s->readBuf) {
                    ptrdiff_t shift = reqStart - s->readBuf;
                    s->readOff -= static_cast<int>(shift);
                    memmove(s->readBuf, reqStart,
                            static_cast<size_t>(s->readOff));
                    s->readBuf[s->readOff] = '\0';
                    end -= shift;
                }
                break;
            }
        }

        // Candidate was garbage --- skip past it and try the next.
        size_t skip = static_cast<size_t>(end - s->readBuf) + static_cast<size_t>(termLen);
        s->readOff -= static_cast<int>(skip);
        memmove(s->readBuf, s->readBuf + skip,
                static_cast<size_t>(s->readOff));
    }
    if (!end || parsed < 2) {
        // Exhausted buffer with no valid request.
        s->readOff = 0;
        return;
    }

    // Sanity check: method must not start with "RTSP/" --- that's a server
    // response line, not a client request.  Some clients (ffmpeg) echo
    // response text when their state machine gets confused by backpressure.
    // Instead of closing (which truncates in-flight RTP data), just clear
    // the buffer and let the client recover on its next poll cycle.
    if (strncmp(methodStr, "RTSP/", 5) == 0) {
        LOG_WARN("Client sent RTSP response line --- clearing buffer");
        s->readOff = 0;
        s->readBuf[0] = '\0';
        return;
    }

    Method method = parseMethod(methodStr);

    // Find headers --- skip the request line and any blank lines that follow.
    char *headersStart = strstr(s->readBuf, "\r\n");
    if (!headersStart) headersStart = strstr(s->readBuf, "\n");
    if (headersStart) {
        if (*headersStart == '\r') headersStart++;
        if (*headersStart == '\n') headersStart++;
        // Skip any additional blank lines (some clients send \r\n\r\n
        // between method line and headers).
        while (*headersStart == '\r' || *headersStart == '\n')
            headersStart++;
    } else {
        headersStart = s->readBuf;
    }

    int cseq = parseCSeq(headersStart);
    if (cseq < 0) {
        // Dump first 200 bytes of request for debugging
        char preview[256];
        int plen = s->readOff < 200 ? s->readOff : 200;
        memcpy(preview, s->readBuf, plen);
        preview[plen] = '\0';
        LOG_WARN("Failed to parse CSeq. Request preview: " << preview);
        cseq = 0;
    }

    // Find request body (for ANNOUNCE, SET_PARAMETER).  Body starts
    // after the double-CRLF that terminates the headers.
    char *bodyStart = nullptr;
    {
        char *endHdrs = strstr(s->readBuf, "\r\n\r\n");
        if (!endHdrs) endHdrs = strstr(s->readBuf, "\n\n");
        if (endHdrs) {
            bodyStart = endHdrs;
            while (*bodyStart == '\r' || *bodyStart == '\n') bodyStart++;
            if (*bodyStart == '\0') bodyStart = nullptr;
        }
    }

    LOG_INFO("RTSP " << methodToString(method) << " " << uri
             << " CSeq=" << cseq);

    // -- Authentication --------------------------------------------------
    std::string authChallenge;
    if (!checkAuth(*s, headersStart, methodStr, authChallenge)) {
        sendResponse(*s, Status::UNAUTHORIZED, cseq,
                     authChallenge.c_str(), nullptr);
        // Consume this request
        size_t consumed2 = static_cast<size_t>(end - s->readBuf) +
                           static_cast<size_t>(termLen);
        {
            const char *cl2 = stristr(s->readBuf, "Content-Length:");
            if (cl2) {
                int bodyLen2 = 0;
                if (sscanf(cl2, "Content-Length: %d", &bodyLen2) == 1 && bodyLen2 > 0)
                    consumed2 += static_cast<size_t>(bodyLen2);
            }
        }
        if (consumed2 < static_cast<size_t>(s->readOff)) {
            memmove(s->readBuf, s->readBuf + consumed2,
                    static_cast<size_t>(s->readOff) - consumed2);
            s->readOff -= static_cast<int>(consumed2);
        } else {
            s->readOff = 0;
        }
        return;
    }

    // -- Dispatch --------------------------------------------------------
    switch (method) {
    case Method::OPTIONS:       handleOptions(idx, cseq);        break;
    case Method::DESCRIBE:      handleDescribe(idx, cseq, uri, headersStart);  break;
    case Method::SETUP:         handleSetup(idx, cseq, uri, headersStart); break;
    case Method::PLAY:          handlePlay(idx, cseq, uri, headersStart);  break;
    case Method::TEARDOWN:      handleTeardown(idx, cseq, headersStart);   break;
    case Method::PAUSE:
        // Pause is a no-op for live streams --- acknowledge silently.
        sendResponse(*s, Status::OK, cseq, nullptr, nullptr);
        break;
    case Method::ANNOUNCE:
        handleAnnounce(idx, cseq, uri, headersStart, bodyStart);
        break;
    case Method::RECORD:
        handleRecord(idx, cseq, headersStart);
        break;
    case Method::GET_PARAMETER:
    case Method::SET_PARAMETER:
        LOG_DEBUG("RTSP " << methodToString(method));
        sendResponse(*s, Status::OK, cseq, nullptr, nullptr);
        break;
    default:
        LOG_WARN("Unsupported method (clearing buffer): " << methodStr);
        s->readOff = 0;
        return;
    }

    // Consume the processed request from the buffer.
    // Account for any body (e.g. ANNOUNCE SDP) specified by Content-Length.
    size_t consumed = static_cast<size_t>(end - s->readBuf) +
                      static_cast<size_t>(termLen); // past the terminator
    {
        const char *cl = stristr(s->readBuf, "Content-Length:");
        if (cl) {
            int bodyLen = 0;
            if (sscanf(cl, "Content-Length: %d", &bodyLen) == 1 && bodyLen > 0)
                consumed += static_cast<size_t>(bodyLen);
        }
    }
    if (consumed < static_cast<size_t>(s->readOff)) {
        memmove(s->readBuf, s->readBuf + consumed,
                static_cast<size_t>(s->readOff) - consumed);
        s->readOff -= static_cast<int>(consumed);
    } else {
        s->readOff = 0;
    }
}

// -- OPTIONS ----------------------------------------------------------------

void RtspServer::handleOptions(int idx, int cseq) {
    auto &s = sessions_[idx];
    sendResponse(*s, Status::OK, cseq,
                 "Public: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN, "
                 "PAUSE, GET_PARAMETER, SET_PARAMETER\r\n",
                 nullptr);
}

// -- DESCRIBE ---------------------------------------------------------------

void RtspServer::handleDescribe(int idx, int cseq, const char *uri,
                               const char *headers) {
    auto &s = sessions_[idx];

    // Check if client requested ONVIF backchannel (Section 5.3)
    bool clientWantsBackchannel =
        headers && stristr(headers, "Require:") &&
        stristr(headers, "www.onvif.org/ver20/backchannel");

    // -- Check audio-only endpoints first ------------------------------
    for (size_t i = 0; i < audioOnlyStreams_.size(); i++) {
        const auto &acfg = audioOnlyStreams_[i].config;
        if (!acfg.endpoint.empty() && strstr(uri, acfg.endpoint.c_str())) {
            SockAddr localAddr;
            socklen_t len = sizeof(localAddr);
            char serverIp[64];
            snprintf(serverIp, sizeof(serverIp), "%s", kAnyAddrStr);
            if (getsockname(s->fd, (struct sockaddr *)&localAddr, &len) == 0)
                addrToStr(localAddr, serverIp, sizeof(serverIp));

            std::string sdp = generateAudioOnlySdp(acfg, serverIp, streamName_.c_str());
            char hdr[256];
            snprintf(hdr, sizeof(hdr),
                     "Content-Type: application/sdp\r\n"
                     "Content-Length: %zu\r\n", sdp.size());
            sendResponse(*s, Status::OK, cseq, hdr, sdp.c_str());
            return;
        }
    }

    // -- Backchannel probe (e.g. /backchannel) ------------------------
    if (strstr(uri, "backchannel")) {
        SockAddr localAddr;
        socklen_t len = sizeof(localAddr);
        char serverIp[64];
        snprintf(serverIp, sizeof(serverIp), "%s", kAnyAddrStr);
        if (getsockname(s->fd, (struct sockaddr *)&localAddr, &len) == 0)
            addrToStr(localAddr, serverIp, sizeof(serverIp));

        // Always return backchannel SDP --- never fall through to video.
        // When disabled, the generator falls back to a basic PCMU track.
        std::vector<BackchannelConfig> fmts;
        if (backchannelEnabled_)
            fmts = backchannelFormats_;
        std::string sdp = generateBackchannelSdp(fmts,
                                                  serverIp, streamName_.c_str());
        char hdr[256];
        snprintf(hdr, sizeof(hdr),
                 "Content-Type: application/sdp\r\n"
                 "Content-Length: %zu\r\n", sdp.size());
        sendResponse(*s, Status::OK, cseq, hdr, sdp.c_str());
        return;
    }

    // Find which stream this URI refers to
    // URI could be: rtsp://host:port/ch0  or just /ch0
    int videoIdx = -1;
    for (size_t i = 0; i < videoStreams_.size(); i++) {
        if (strstr(uri, videoStreams_[i].config.endpoint.c_str())) {
            videoIdx = static_cast<int>(i);
            break;
        }
    }
    if (videoIdx < 0) {
        // A URI with no path (host root) defaults to the first stream. A URI
        // that names a stream we do not serve -- e.g. a disabled substream --
        // must be refused rather than silently return stream 0.
        const char *scheme = strstr(uri, "://");
        const char *path = scheme ? strchr(scheme + 3, '/') : strchr(uri, '/');
        const bool hasStreamPath = path && path[1] != '\0';
        if (!hasStreamPath && !videoStreams_.empty())
            videoIdx = 0;
    }

    if (videoIdx < 0) {
        sendResponse(*s, Status::NOT_FOUND, cseq, nullptr, nullptr);
        return;
    }

    // Update codec config from latest encoder state
    auto &ve = videoStreams_[static_cast<size_t>(videoIdx)];
    {
        auto &vs = ve.state;
        std::lock_guard<std::mutex> lock(vs->codec_config_mutex);
        if (vs->have_sps) {
            ve.config.sps = vs->latest_sps;
            ve.config.pps = vs->latest_pps;
            if (vs->have_vps) ve.config.vps = vs->latest_vps;
            ve.config.haveCodecConfig = true;
        }
    }

    const AudioStreamConfig *audioCfg = nullptr;
    AudioStreamConfig tmpAudio;
    if (!audioStreams_.empty()) {
        tmpAudio = audioStreams_[0].config;
        audioCfg = &tmpAudio;
    }

    // Get server IP from the socket
    SockAddr localAddr;
    socklen_t len = sizeof(localAddr);
    char serverIp[64];
    snprintf(serverIp, sizeof(serverIp), "%s", kAnyAddrStr);
    if (getsockname(s->fd, (struct sockaddr *)&localAddr, &len) == 0) {
        addrToStr(localAddr, serverIp, sizeof(serverIp));
    }

    const std::vector<BackchannelConfig> *bcfg =
        (backchannelEnabled_ && clientWantsBackchannel)
            ? &backchannelFormats_ : nullptr;
    const SubtitleStreamConfig *scfg =
        subtitleStreams_.empty() ? nullptr : &subtitleStreams_[0].config;
    std::string sdp = generateSdp(ve.config, audioCfg, serverIp, streamName_.c_str(),
                                  bcfg, scfg);

    char hdr[256];
    snprintf(hdr, sizeof(hdr),
             "Content-Type: application/sdp\r\n"
             "Content-Length: %zu\r\n",
             sdp.size());

    sendResponse(*s, Status::OK, cseq, hdr, sdp.c_str());
}

// -- SETUP ------------------------------------------------------------------

void RtspServer::handleSetup(int idx, int cseq, const char *uri,
                             const char *headers) {
    auto &s = sessions_[idx];

    // -- Detect stream type from URI first ------------------------------
    // Check audio-only endpoints (/mic, etc.)
    bool isAudioOnlyEndpoint = false;
    for (const auto &entry : audioOnlyStreams_) {
        if (!entry.config.endpoint.empty() && strstr(uri, entry.config.endpoint.c_str())) {
            isAudioOnlyEndpoint = true;
            s->audioOnly = true;
            break;
        }
    }

    bool isAudio = (strstr(uri, "track2") != nullptr);
    bool isVideo = (strstr(uri, "track1") != nullptr);
    bool isSubtitle = (strstr(uri, "track4") != nullptr) &&
                       !subtitleStreams_.empty();
    // Backchannel: client negotiated via ANNOUNCE, then SETUPs
    // with the SDP's control URL (typically "track0" or similar).
    bool isBackchannel = (strstr(uri, "track3") != nullptr ||
                          strstr(uri, "track0") != nullptr ||
                          strstr(uri, "backchannel") != nullptr) &&
                          backchannelEnabled_;

    if (isBackchannel && backchannelEnabled_) {
        handleBackchannelSetup(idx, cseq, uri, headers);
        return;
    }

    // Subtitle track setup
    if (isSubtitle) {
        handleSubtitleSetup(*s, headers, uri);
        char subHdr[256];
        if (s->subtitleTcp) {
            snprintf(subHdr, sizeof(subHdr),
                     "Transport: RTP/AVP/TCP;unicast;interleaved=%d-%d\r\n"
                     "Session: %s;timeout=65\r\n",
                     s->subtitleInterleavedRtp, s->subtitleInterleavedRtcp,
                     s->sessionId);
        } else {
            snprintf(subHdr, sizeof(subHdr),
                     "Transport: RTP/AVP;unicast;client_port=%d-%d;server_port=%d-%d\r\n"
                     "Session: %s\r\n",
                     s->subtitleClientRtpPort, s->subtitleClientRtcpPort,
                     s->subtitleServerRtpPort, s->subtitleServerRtcpPort,
                     s->sessionId);
        }
        sendResponse(*s, Status::OK, cseq, subHdr, nullptr);
        return;
    }

    // Audio-only endpoints: track1 is audio
    if (isAudioOnlyEndpoint && isVideo) {
        isVideo = false;
        isAudio = true;
    }

    // Fallback: if no trackID, assume first is video (for legacy clients)
    if (!isAudio && !isVideo) {
        if (isAudioOnlyEndpoint) {
            isAudio = true;
        } else {
            isVideo = (s->videoChn < 0);
            isAudio = !isVideo && !audioStreams_.empty();
        }
    }

    // -- Parse transport ------------------------------------------------
    const char *t = stristr(headers, "Transport:");
    if (t && stristr(t, "RTP/AVP/TCP")) {
        s->tcpInterleaved = true;
        const char *il = strstr(t, "interleaved=");
        if (il) {
            int rtpCh, rtcpCh;
            if (sscanf(il, "interleaved=%d-%d", &rtpCh, &rtcpCh) == 2) {
                if (isAudio) {
                    s->audioInterleavedRtp  = static_cast<uint8_t>(rtpCh);
                    s->audioInterleavedRtcp = static_cast<uint8_t>(rtcpCh);
                } else {
                    s->videoInterleavedRtp  = static_cast<uint8_t>(rtpCh);
                    s->videoInterleavedRtcp = static_cast<uint8_t>(rtcpCh);
                }
            }
        }
    } else if (t && stristr(t, "RTP/AVP")) {
        // UDP transport: parse client_port and create server UDP sockets
        s->tcpInterleaved = false;

        // Save client address for sendto
        socklen_t alen = sizeof(s->clientAddr);
        if (getpeername(s->fd, (sockaddr *)&s->clientAddr, &alen) == 0)
            s->clientAddrLen = alen;

        // Parse client ports
        int clientRtpPort = 0, clientRtcpPort = 0;
        const char *cp = stristr(t, "client_port=");
        if (cp)
            sscanf(cp, "client_port=%d-%d", &clientRtpPort, &clientRtcpPort);

        // Save client target ports per stream
        uint16_t *outClientRtp  = isVideo ? &s->videoClientRtpPort  : &s->audioClientRtpPort;
        uint16_t *outClientRtcp = isVideo ? &s->videoClientRtcpPort : &s->audioClientRtcpPort;
        *outClientRtp  = static_cast<uint16_t>(clientRtpPort  > 0 ? clientRtpPort  : 5004);
        *outClientRtcp = static_cast<uint16_t>(clientRtcpPort > 0 ? clientRtcpPort : 5005);

        // Create and bind server UDP sockets (any available port)
        auto createUdpSocket = [](uint16_t &outPort) -> int {
            int sock = socket(kAddrFamily, SOCK_DGRAM, 0);
            if (sock >= 0) {
                setNonBlocking(sock);
                SockAddr addr{};
                initAnyAddr(addr, 0); // let kernel pick the port
                bind(sock, (sockaddr *)&addr, sizeof(addr));
                socklen_t slen = sizeof(addr);
                SockAddr bound{};
                getsockname(sock, (sockaddr *)&bound, &slen);
                outPort = addrPort(bound);
            }
            return sock;
        };

        if (isVideo) {
            closeFdIfOpen(s->videoRtpSock);
            closeFdIfOpen(s->videoRtcpSock);
            s->videoRtpSock   = createUdpSocket(s->videoServerRtpPort);
            s->videoRtcpSock  = createUdpSocket(s->videoServerRtcpPort);
        } else {
            closeFdIfOpen(s->audioRtpSock);
            closeFdIfOpen(s->audioRtcpSock);
            s->audioRtpSock   = createUdpSocket(s->audioServerRtpPort);
            s->audioRtcpSock  = createUdpSocket(s->audioServerRtcpPort);
        }

        // Size the UDP RTP send buffers generously. A 1080p IDR frame is a
        // burst of ~80+ fragments (~120KB); the default Linux UDP send buffer
        // (~16-64KB) overflows under that burst, sendto() returns EAGAIN, and
        // the packetizer drops the rest of the NAL -> decoder desync. A 1MB
        // buffer holds a full IDR burst so fragments are never dropped locally.
        auto setUdpSendBuf = [](int sock, int size) {
            if (sock >= 0 && size > 0)
                setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
        };
        int videoUdpBuf = 1024 * 1024;
        int audioUdpBuf = 64 * 1024;
        if (isVideo) {
            setUdpSendBuf(s->videoRtpSock,  videoUdpBuf);
            setUdpSendBuf(s->videoRtcpSock, audioUdpBuf);
        } else {
            setUdpSendBuf(s->audioRtpSock,  audioUdpBuf);
            setUdpSendBuf(s->audioRtcpSock, audioUdpBuf);
        }
    }

    // -- Assign stream --------------------------------------------------
    if (isVideo) {
        strncpy(s->videoSetupUrl, uri, sizeof(s->videoSetupUrl) - 1);
        int vIdx = -1;
        for (size_t i = 0; i < videoStreams_.size(); i++) {
            if (strstr(uri, videoStreams_[i].config.endpoint.c_str())) {
                vIdx = static_cast<int>(i);
                break;
            }
        }
        if (vIdx < 0 && !videoStreams_.empty()) vIdx = 0;

        if (vIdx >= 0) {
            s->videoChn = videoStreams_[static_cast<size_t>(vIdx)].chn;
            if (sendBufSize_ > 0) {
                setsockopt(s->fd, SOL_SOCKET, SO_SNDBUF,
                           &sendBufSize_, sizeof(sendBufSize_));
            }
            if (sendTimeoutS_ > 0) {
                struct timeval tv;
                tv.tv_sec  = sendTimeoutS_;
                tv.tv_usec = 0;
                setsockopt(s->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
            }
        }
    } else if (isAudio) {
        strncpy(s->audioSetupUrl, uri, sizeof(s->audioSetupUrl) - 1);
        s->hasAudio = true;
    }

    // Generate session ID on first SETUP (if not already set)
    if (!s->hasValidSession()) {
        snprintf(s->sessionId, sizeof(s->sessionId), "%08X",
                 static_cast<unsigned>(time(nullptr)) ^
                 static_cast<unsigned>(rand()));
    }

    // Build transport response --- per-track interleaved channels
    char hdr[512];
    if (s->tcpInterleaved) {
        int rtpCh  = isVideo ? s->videoInterleavedRtp  : s->audioInterleavedRtp;
        int rtcpCh = isVideo ? s->videoInterleavedRtcp : s->audioInterleavedRtcp;
        snprintf(hdr, sizeof(hdr),
                 "Transport: RTP/AVP/TCP;unicast;interleaved=%d-%d\r\n"
                 "Session: %s;timeout=65\r\n",
                 rtpCh, rtcpCh, s->sessionId);
    } else {
        // UDP: report server ports so client knows where to receive from
        if (isVideo) {
            snprintf(hdr, sizeof(hdr),
                     "Transport: RTP/AVP;unicast;client_port=%d-%d;server_port=%d-%d\r\n"
                     "Session: %s\r\n",
                     s->videoClientRtpPort, s->videoClientRtcpPort,
                     s->videoServerRtpPort, s->videoServerRtcpPort,
                     s->sessionId);
        } else {
            snprintf(hdr, sizeof(hdr),
                     "Transport: RTP/AVP;unicast;client_port=%d-%d;server_port=%d-%d\r\n"
                     "Session: %s\r\n",
                     s->audioClientRtpPort, s->audioClientRtcpPort,
                     s->audioServerRtpPort, s->audioServerRtcpPort,
                     s->sessionId);
        }
    }

    sendResponse(*s, Status::OK, cseq, hdr, nullptr);
}

// -- PLAY -------------------------------------------------------------------

void RtspServer::handlePlay(int idx, int cseq, const char *uri,
                            const char *headers) {
    auto &s = sessions_[idx];

    // Validate session
    const char *sh = stristr(headers, "Session:");
    if (!sh || !s->hasValidSession()) {
        sendResponse(*s, Status::SESSION_NOT_FOUND, cseq, nullptr, nullptr);
        return;
    }

    if (s->videoChn < 0 && !s->hasAudio && !s->audioOnly && !s->backchannel &&
        !s->hasSubtitles) {
        sendResponse(*s, Status::BAD_REQUEST, cseq, nullptr, nullptr);
        return;
    }

    // -- Admission control ------------------------------------------------
    // Bound concurrent consumers per stream so a slow NVR cannot pull more
    // main-stream copies than the device can hold.  0 disables the cap.
    if (s->videoChn >= 0 && cfg && cfg->rtsp.max_clients > 0 &&
        activePlayers_[s->videoChn] >= cfg->rtsp.max_clients) {
        LOG_WARN("PLAY refused: ch" << s->videoChn << " at max_clients="
                                    << cfg->rtsp.max_clients);
        sendResponse(*s, Status::SERVICE_UNAVAILABLE, cseq, nullptr, nullptr);
        return;
    }

    // -- Set up video tap ------------------------------------------------
    if (s->videoChn >= 0 && !s->videoTap) {
        s->videoTap = std::make_shared<MsgChannel<H264NALUnit>>(
            MSG_CHANNEL_SIZE * 2, VIDEO_TAP_MAX_BYTES);
        s->videoTapId = register_video_tap(
            s->videoChn,
            s->videoTap,
            []() {})
            .id;

        // Ensure video frames flow while this player is attached
        if (s->videoChn < NUM_VIDEO_CHANNELS && global_video[s->videoChn]) {
            activePlayers_[s->videoChn]++;
            video_consumer_add(s->videoChn);
            // Request fresh IDR so client gets SPS/PPS immediately
            IMP_Encoder_RequestIDR(s->videoChn);
        }

        s->codecConfigSent = false;
        s->videoGate.gap();
        s->videoTapEvictions = 0;
        s->videoFrameCount = 0;
        s->videoStartAnchorUs = -1;
        s->lastFrameRtpTs = 0;
        s->hasFrameRtpTs = false;

        // Flush any NALs that accumulated in the tap between
        // registration and the first drain cycle.  Without this,
        // stale frames arrive in a burst and ffplay's jitter
        // buffer overflows on startup.
        s->videoTap->clear();
        s->hasAudioRtpTs = false;
    }

    // -- Set up audio tap ------------------------------------------------
    if (s->hasAudio && !s->audioTap && global_audio[0]) {
        s->audioTap = std::make_shared<MsgChannel<AudioFrame>>(
            MSG_CHANNEL_SIZE * 3, AUDIO_TAP_MAX_BYTES);
        s->audioTapId = register_audio_tap(
            0, s->audioTap,
            []() {})
            .id;

        activeAudioPlayers_++;
        audio_consumer_add();
    }

    s->playing = true;

    LOG_INFO("PLAY started: ch=" << s->videoChn
             << " hasAudio=" << s->hasAudio
             << " hasSubtitles=" << s->hasSubtitles
             << " players=" << (s->videoChn >= 0 ? activePlayers_[s->videoChn] : 0));

    // -- Activate backchannel on PLAY (ONVIF Streaming Spec S5.3) ----
    // go2rtc sends PLAY to start the backchannel, not RECORD.
    // Guard per-session (not on the global count) so that multiple
    // concurrent backchannel sessions each pair one increment with one
    // decrement on close.
    if (s->backchannel && global_backchannel && !s->backchannelActive) {
        s->backchannelActive = true;
        global_backchannel->is_sending.fetch_add(1, std::memory_order_release);
        global_backchannel->should_grab_frames.notify_one();
        LOG_INFO("Backchannel activated via PLAY");
    }

    // -- Send RTSP response ---------------------------------------------
    char hdr[1024];
    // Single-stream RTP-Info: dual-stream RTP-Info blocks ffmpeg >=7
    // even when no audio data is sent.
    snprintf(hdr, sizeof(hdr),
             "Session: %s\r\n"
             "Range: npt=0.000-\r\n"
             "RTP-Info: url=%s;seq=%u;rtptime=%u\r\n",
             s->sessionId,
             s->videoSetupUrl[0] ? s->videoSetupUrl : uri,
             s->videoRtp.seq,
             s->videoRtp.timestamp);

    sendResponse(*s, Status::OK, cseq, hdr, nullptr);

    // Send initial RTCP SR immediately after the PLAY response.
    // The RTP-Info header above advertises rtptime=0; this SR pairs
    // that same RTP timestamp 0 with the current NTP wall-clock time
    // so receivers can compute PTS from the very first RTP packet.
    //
    // Burst 3 copies with a 5 ms gap between each.  For TCP interleaved
    // transport the first copy is sufficient (TCP ordering guarantees it
    // precedes RTP data).  For UDP transport the SR travels on a separate
    // socket from RTP data; the burst compensates for UDP's lack of
    // ordering and occasional packet loss.  Receivers that see duplicate
    // SRs will simply update their NTP->RTP mapping to the same values.
    sendRtcpSr(*s);
    usleep(5000);
    sendRtcpSr(*s);
    usleep(5000);
    sendRtcpSr(*s);
}

// -- TEARDOWN ---------------------------------------------------------------

void RtspServer::handleTeardown(int idx, int cseq, const char *headers) {
    auto &s = sessions_[idx];
    const char *sh = stristr(headers, "Session:");
    (void)sh;

    sendResponse(*s, Status::OK, cseq, nullptr, nullptr);

    // Clean up this session
    closeClient(idx);
}

// -- ANNOUNCE (backchannel SDP from client) ---------------------------------

void RtspServer::handleAnnounce(int idx, int cseq, const char *,
                                const char *, const char *body) {
    auto &s = sessions_[idx];
    if (!backchannelEnabled_) {
        sendResponse(*s, Status::NOT_FOUND, cseq, nullptr, nullptr);
        return;
    }
    // Parse the client's SDP to detect audio codec.  Look for
    // "m=audio" and extract the payload type, then match rtpmap.
    int pt = -1;
    if (body) {
        const char *m = stristr(body, "m=audio");
        if (m) {
            int rtpPort;
            int parsedPt;
            if (sscanf(m, "m=audio %d RTP/AVP %d", &rtpPort, &parsedPt) == 2)
                pt = parsedPt;
            else if (sscanf(m, "m=audio %d RTP/AVP %d", &rtpPort, &parsedPt) == 1) {
                // Some clients put PT on next line
                const char *a = stristr(body, "a=rtpmap:");
                if (a) sscanf(a, "a=rtpmap:%d", &parsedPt);
                pt = parsedPt;
            }
        }
    }
    if (pt < 0) {
        // Default to PCMU if we can't parse
        pt = 0;
    }
    // Validate against supported formats
    bool valid = false;
    for (const auto &bc : backchannelFormats_) {
        if (bc.payloadType == pt) { valid = true; break; }
    }
    if (!valid) {
        LOG_WARN("Backchannel: unsupported PT " << pt << ", falling back to PCMU");
        pt = 0;
    }
    s->backchannelPayloadType = pt;
    // Generate session ID for subsequent SETUP/RECORD
    if (!s->hasValidSession()) {
        snprintf(s->sessionId, sizeof(s->sessionId), "%08X",
                 static_cast<unsigned>(time(nullptr)) ^
                 static_cast<unsigned>(rand()));
    }
    char hdr[128];
    snprintf(hdr, sizeof(hdr), "Session: %s\r\n", s->sessionId);
    LOG_INFO("Backchannel ANNOUNCE: PT=" << pt << " session=" << s->sessionId);
    sendResponse(*s, Status::OK, cseq, hdr, nullptr);
}

// -- RECORD (start backchannel) ------------------------------------------

void RtspServer::handleRecord(int idx, int cseq, const char *) {
    auto &s = sessions_[idx];
    if (!backchannelEnabled_ || (s->backchannelPayloadType < 0 && backchannelFormats_.empty())) {
        sendResponse(*s, Status::NOT_FOUND, cseq, nullptr, nullptr);
        return;
    }
    s->backchannel = true;
    s->playing = true;  // needed for event loop to drain this session
    // Notify BackchannelWorker that data may arrive (once per session;
    // repeated RECORD must not increment is_sending twice)
    if (global_backchannel && !s->backchannelActive) {
        s->backchannelActive = true;
        global_backchannel->is_sending.fetch_add(1, std::memory_order_release);
        global_backchannel->should_grab_frames.notify_one();
    }
    LOG_INFO("Backchannel RECORD started, PT=" << s->backchannelPayloadType);
    sendResponse(*s, Status::OK, cseq, nullptr, nullptr);
}

// -- Backchannel SETUP --------------------------------------------------

void RtspServer::handleSubtitleSetup(Session &s, const char *headers,
                                     const char *uri) {
    // Extract video channel from URI (e.g. /ch0/track4 -> chn=0)
    if (s.videoChn < 0 && uri) {
        const char *ch = strstr(uri, "/ch");
        if (ch) {
            int c = atoi(ch + 3);
            if (c >= 0 && c < NUM_VIDEO_CHANNELS)
                s.videoChn = c;
        }
    }
    // Generate session ID if not already set
    if (!s.hasValidSession()) {
        snprintf(s.sessionId, sizeof(s.sessionId), "%08X",
                 static_cast<unsigned>(time(nullptr)) ^
                 static_cast<unsigned>(rand()));
    }
    const char *t = stristr(headers, "Transport:");
    LOG_DEBUG("subtitle SETUP: transport=" << (t ? t : "(null)"));
    if (t && stristr(t, "RTP/AVP/TCP")) {
        s.subtitleTcp = true;
        const char *il = strstr(t, "interleaved=");
        if (il) {
            int rtpCh, rtcpCh;
            if (sscanf(il, "interleaved=%d-%d", &rtpCh, &rtcpCh) == 2) {
                s.subtitleInterleavedRtp  = static_cast<uint8_t>(rtpCh);
                s.subtitleInterleavedRtcp = static_cast<uint8_t>(rtcpCh);
                LOG_INFO("subtitle: TCP interleaved=" << rtpCh << "-" << rtcpCh);
            }
        }
    } else if (t && stristr(t, "RTP/AVP")) {
        // UDP: parse client ports and create server sockets
        int clientRtpPort = 0, clientRtcpPort = 0;
        const char *cp = stristr(t, "client_port=");
        if (cp)
            sscanf(cp, "client_port=%d-%d", &clientRtpPort, &clientRtcpPort);
        s.subtitleClientRtpPort  = static_cast<uint16_t>(clientRtpPort  > 0 ? clientRtpPort  : 5008);
        s.subtitleClientRtcpPort = static_cast<uint16_t>(clientRtcpPort > 0 ? clientRtcpPort : 5009);

        // Save client address for sendto --- without this, subtitle
        // packets go to 0.0.0.0 and are silently dropped.
        socklen_t alen = sizeof(s.clientAddr);
        if (getpeername(s.fd, (sockaddr *)&s.clientAddr, &alen) == 0)
            s.clientAddrLen = alen;

        auto createUdpSocket = [](uint16_t &outPort) -> int {
            int sock = socket(kAddrFamily, SOCK_DGRAM, 0);
            if (sock >= 0) {
                setNonBlocking(sock);
                SockAddr addr{};
                initAnyAddr(addr, 0);
                bind(sock, (sockaddr *)&addr, sizeof(addr));
                socklen_t slen = sizeof(addr);
                SockAddr bound{};
                getsockname(sock, (sockaddr *)&bound, &slen);
                outPort = addrPort(bound);
            }
            return sock;
        };
        closeFdIfOpen(s.subtitleRtpSock);
        closeFdIfOpen(s.subtitleRtcpSock);
        s.subtitleRtpSock   = createUdpSocket(s.subtitleServerRtpPort);
        s.subtitleRtcpSock  = createUdpSocket(s.subtitleServerRtcpPort);
    }
    s.hasSubtitles = true;
}

void RtspServer::handleBackchannelSetup(int idx, int cseq,
                                        const char *uri, const char *headers) {
    auto &s = sessions_[idx];

    // If no ANNOUNCE was sent, pick first available codec
    if (s->backchannelPayloadType < 0 && !backchannelFormats_.empty())
        s->backchannelPayloadType = backchannelFormats_[0].payloadType;

    const char *t = stristr(headers, "Transport:");

    if (t && stristr(t, "RTP/AVP/TCP")) {
        s->tcpInterleaved = true;
        s->backchannel = true;  // allow PLAY to succeed before RECORD
        const char *il = strstr(t, "interleaved=");
        if (il) {
            int rtpCh, rtcpCh;
            if (sscanf(il, "interleaved=%d-%d", &rtpCh, &rtcpCh) == 2) {
                s->backchannelInterleavedRtp  = static_cast<uint8_t>(rtpCh);
                s->backchannelInterleavedRtcp = static_cast<uint8_t>(rtcpCh);
            }
        }
        // Generate session ID
        if (!s->hasValidSession()) {
            snprintf(s->sessionId, sizeof(s->sessionId), "%08X",
                     static_cast<unsigned>(time(nullptr)) ^
                     static_cast<unsigned>(rand()));
        }
        char hdr[256];
        snprintf(hdr, sizeof(hdr),
                 "Transport: RTP/AVP/TCP;unicast;interleaved=%d-%d\r\n"
                 "Session: %s;timeout=65\r\n",
                 s->backchannelInterleavedRtp, s->backchannelInterleavedRtcp,
                 s->sessionId);
        sendResponse(*s, Status::OK, cseq, hdr, nullptr);
        return;
    }

    // UDP fallback
    // (TCP handled above, UDP below)

    // Parse client RTP port
    int clientRtpPort = 0, clientRtcpPort = 0;
    if (t) {
        const char *cp = stristr(t, "client_port=");
        if (cp)
            sscanf(cp, "client_port=%d-%d", &clientRtpPort, &clientRtcpPort);
    }
    s->backchannelClientRtpPort = static_cast<uint16_t>(clientRtpPort > 0 ? clientRtpPort : 5004);

    // Save client address for recvfrom identification
    socklen_t alen = sizeof(s->clientAddr);
    if (getpeername(s->fd, (sockaddr *)&s->clientAddr, &alen) != 0)
        s->clientAddrLen = 0;
    else
        s->clientAddrLen = alen;

    // Create UDP socket to receive backchannel RTP.  A repeated SETUP
    // replaces the socket; close the old one instead of leaking it.
    closeFdIfOpen(s->backchannelRtpSock);
    int sock = socket(kAddrFamily, SOCK_DGRAM, 0);
    if (sock >= 0) {
        setNonBlocking(sock);
        SockAddr addr{};
        initAnyAddr(addr, 0);
        bind(sock, (sockaddr *)&addr, sizeof(addr));
        socklen_t slen = sizeof(addr);
        SockAddr bound{};
        getsockname(sock, (sockaddr *)&bound, &slen);
        s->backchannelServerRtpPort = addrPort(bound);
        s->backchannelRtpSock = sock;
    }

    if (s->backchannelRtpSock < 0) {
        sendResponse(*s, Status::INTERNAL_ERROR, cseq, nullptr, nullptr);
        return;
    }

    // Mark the session as a backchannel receiver so that PLAY activates
    // it (ONVIF S5.3) and the event loop reads the UDP socket.  The TCP
    // interleaved branch above does the same; without this, UDP clients
    // that activate via PLAY were silently ignored.
    s->backchannel = true;

    // Generate session ID on first SETUP
    if (!s->hasValidSession()) {
        snprintf(s->sessionId, sizeof(s->sessionId), "%08X",
                 static_cast<unsigned>(time(nullptr)) ^
                 static_cast<unsigned>(rand()));
    }

    char hdr[512];
    snprintf(hdr, sizeof(hdr),
             "Transport: RTP/AVP;unicast;client_port=%d-%d;server_port=%d-%d\r\n"
             "Session: %s\r\n",
             s->backchannelClientRtpPort,
             s->backchannelClientRtpPort + 1,
             s->backchannelServerRtpPort,
             s->backchannelServerRtpPort + 1,
             s->sessionId);
    sendResponse(*s, Status::OK, cseq, hdr, nullptr);
}

// -- Response sending -------------------------------------------------------

void RtspServer::sendResponse(Session &s, Status status, int cseq,
                               const char *extraHeaders, const char *body) {
    char buf[RTSP_BUF_SIZE];
    int len;

    len = snprintf(buf, sizeof(buf),
                   "RTSP/1.0 %d %s\r\n"
                   "CSeq: %d\r\n"
                   "%s"
                   "\r\n"
                   "%s",
                   static_cast<int>(status), statusToString(status),
                   cseq,
                   extraHeaders ? extraHeaders : "",
                   body ? body : "");

    LOG_INFO("RESPONSE CSeq=" << cseq << " status=" << static_cast<int>(status)
             << " len=" << len);

    // Ensure the response ends with \r\n
    if (len < 2 || (len >= 2 && (buf[len-2] != '\r' || buf[len-1] != '\n'))) {
        if (static_cast<size_t>(len) + 2 < sizeof(buf)) {
            buf[len++] = '\r';
            buf[len++] = '\n';
        }
    }

    ssize_t sent = send(s.fd, buf, static_cast<size_t>(len), MSG_DONTWAIT | MSG_NOSIGNAL);
    if (sent >= 0) {
        // Partial send --- buffer the remainder for retry
        size_t written = static_cast<size_t>(sent);
        if (written < static_cast<size_t>(len)) {
            size_t remain = static_cast<size_t>(len) - written;
            size_t copy = remain;
            if (copy > sizeof(s.pendingResp)) copy = sizeof(s.pendingResp);
            memcpy(s.pendingResp, buf + written, copy);
            s.pendingRespLen = copy;
            s.pendingRespOff = 0;
        }
    } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
        // Full send failed --- buffer entire response for retry
        LOG_WARN("sendResponse EAGAIN --- deferring");
        size_t copy = static_cast<size_t>(len);
        if (copy > sizeof(s.pendingResp)) copy = sizeof(s.pendingResp);
        memcpy(s.pendingResp, buf, copy);
        s.pendingRespLen = copy;
        s.pendingRespOff = 0;
    }
    // Other errors: silently drop (client will timeout and reconnect)
}

// -- Shared RTP packet send (used by video and audio output lambdas) --------

bool RtspServer::sendRtpPacket(Session &s, uint8_t chan,
                                const uint8_t *pkt, size_t len,
                                int rtpSock, uint16_t clientRtpPort,
                                int *fragCount) {
    if (!s.tcpInterleaved) {
        // UDP: send to client via UDP socket
        if (rtpSock < 0) return false;
        SockAddr target = s.clientAddr;
        setAddrPort(target, clientRtpPort);
        ssize_t n = sendto(rtpSock, pkt, len, MSG_DONTWAIT,
                           (sockaddr *)&target, sizeof(target));
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            bool sent = false;
            // Retry for up to ~100 ms (4 x 25 ms) before aborting the NAL.
            // The old 500 ms window (10 x 50 ms) froze the single-threaded
            // event loop too long on WiFi links with high retransmit rates,
            // starving other clients and piling up softnet drops.
            for (int retry = 0; retry < 4; retry++) {
                struct pollfd pfd;
                pfd.fd = rtpSock;
                pfd.events = POLLOUT;
                if (poll(&pfd, 1, 25) > 0) {
                    n = sendto(rtpSock, pkt, len, MSG_DONTWAIT,
                               (sockaddr *)&target, sizeof(target));
                    if (n > 0 && static_cast<size_t>(n) == len) {
                        sent = true;
                        break;
                    }
                    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
                        break;
                }
            }
            if (!sent) {
                static int udp_stall_count = 0;
                if (udp_stall_count++ < 3)
                    LOG_WARN("UDP send buffer stalled >=100ms, "
                             "aborting NAL to avoid mid-frame corruption"
                             " (ch=" << static_cast<int>(chan) << ")");
                return false;
            }
        }
        if (n < 0 || static_cast<size_t>(n) != len) {
            static int udp_err_count = 0;
            if (udp_err_count++ < 3)
                LOG_ERROR("UDP RTP send error (ch="
                          << static_cast<int>(chan) << "): "
                          << strerror(errno));
            return false;
        }
        // UDP burst pacing removed: on WiFi links with high retransmission
        // rates, spreading the burst over time widens the window for losses.
        // The 1 MB send buffer (set above) absorbs burst variability; the
        // stall-retry logic in sendRtpPacket handles EAGAIN when the kernel
        // TX queue is full.
        (void)fragCount; // retained for ABI; pacing is intentionally disabled
        return true;
    }

    // TCP interleaved: non-blocking send with queue.
    uint8_t buf[1504];
    size_t total = len + 4;
    if (total > sizeof(buf)) return false;
    buf[0] = '$';
    buf[1] = chan;
    buf[2] = static_cast<uint8_t>((len >> 8) & 0xFF);
    buf[3] = static_cast<uint8_t>(len & 0xFF);
    memcpy(buf + 4, pkt, len);

    // Fast path: nothing queued, try a direct non-blocking send.
    if (s.sendQueue.empty()) {
        ssize_t n = send(s.fd, buf, total, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (static_cast<size_t>(n) == total) return true;
        size_t sent = (n > 0) ? static_cast<size_t>(n) : 0;
        size_t remain = total - sent;
        if (s.sendQueueBytes() + remain > SEND_QUEUE_HARD_CAP)
            return false;
        s.sendQueue.insert(s.sendQueue.end(), buf + sent, buf + total);
        return true;
    }

    // Backlogged: append to the contiguous queue.
    if (s.sendQueueBytes() + total > SEND_QUEUE_HARD_CAP)
        return false;
    s.sendQueue.insert(s.sendQueue.end(), buf, buf + total);
    return true;
}

// -- Video timestamp update (extracted from sendVideoNal) ------------------

void RtspServer::updateVideoTimestamp(Session &s, const H264NALUnit &nal,
                                       const uint8_t *nalData, size_t nalLen,
                                       bool isH265) {
    if (!nal.is_frame_start)
        return;

    int64_t ts_us = nal.imp_ts;

    // Determine whether this NAL carries picture data (VCL).
    // SPS/PPS/VPS/SEI/AUD are non-VCL and should not anchor.
    bool isPictureNal = true;
    if (nalLen > 0) {
        if (isH265 && nalLen >= 2) {
            uint8_t t = (nalData[0] >> 1) & 0x3F;
            isPictureNal = (t <= 31);
        } else {
            uint8_t t = nalData[0] & 0x1F;
            isPictureNal = (t == 1 || t == 5);
        }
    }

    // Defer anchor when this is a config-only NAL and we haven't
    // anchored yet.
    if (s.videoStartAnchorUs < 0 && !isPictureNal) {
        if (s.hasFrameRtpTs)
            s.videoRtp.timestamp = s.lastFrameRtpTs + 1;
        s.lastFrameRtpTs = s.videoRtp.timestamp;
        s.hasFrameRtpTs = true;
        struct timespec mono;
        clock_gettime(CLOCK_MONOTONIC, &mono);
        s.lastVideoTsUs = static_cast<int64_t>(mono.tv_sec) * 1000000LL +
                          static_cast<int64_t>(mono.tv_nsec) / 1000LL;
    } else {
        if (s.videoStartAnchorUs < 0) {
            s.videoStartAnchorUs = ts_us;
            struct timespec mono;
            clock_gettime(CLOCK_MONOTONIC, &mono);
            s.videoTsToMonoOffset =
                static_cast<int64_t>(mono.tv_sec) * 1000000LL +
                static_cast<int64_t>(mono.tv_nsec) / 1000LL - ts_us;
        }
        int64_t rel_us = ts_us - s.videoStartAnchorUs;
        // Keep a backward step signed once the session runs, so a new time
        // base behind the anchor reaches followSourceClock as a jump.
        if (rel_us < 0 && !s.hasFrameRtpTs) rel_us = 0;
        uint32_t new_ts = static_cast<uint32_t>(rel_us * 9LL / 100LL);

        struct timespec mono;
        clock_gettime(CLOCK_MONOTONIC, &mono);
        const int64_t monoUs = static_cast<int64_t>(mono.tv_sec) * 1000000LL +
                               static_cast<int64_t>(mono.tv_nsec) / 1000LL;

        if (s.hasFrameRtpTs) {
            int64_t elapsedUs = s.lastVideoTsUs >= 0 ? monoUs - s.lastVideoTsUs : -1;
            int64_t shiftUs = 0;
            new_ts = followSourceClock(new_ts, s.lastFrameRtpTs, 90000,
                                       elapsedUs, shiftUs);
            if (shiftUs != 0) {
                s.videoStartAnchorUs += shiftUs;
                LOG_INFO("ch" << s.videoChn << ": video time base moved by "
                         << shiftUs / 1000 << " ms, re-anchored");
            }
        }
        s.lastFrameRtpTs = new_ts;
        s.hasFrameRtpTs = true;
        s.videoRtp.timestamp = new_ts;
        s.videoFrameCount++;
        s.lastVideoTsUs = monoUs;
    }
}

// -- RTP sending (video) ----------------------------------------------------

bool RtspServer::sendVideoNal(Session &s, const H264NALUnit &nal) {
    if (s.fd < 0) return false;
    if (nal.empty()) return false;

    // Drop whole NALs while this client's send queue is backed up,
    // BEFORE sending any of their bytes.  A partial NAL (the old
    // behaviour: sendRtpPacket bailed at the queue cap mid-NAL)
    // corrupts the client's bitstream until the next IDR; dropping a
    // whole frame only glitches until the next IDR.  Keyframes are
    // dropped too when the queue is deep: a client that cannot drain
    // the stream would otherwise accumulate one ~800KB IDR per GOP in
    // the queue forever (unbounded latency and memory).  Dropping
    // everything bounds the queue at the watermark + one NAL, and the
    // client re-syncs on the first IDR that fits after its socket
    // drains.  Rate-limited WARN reports queue depth and drops.
    if (s.sendQueueBytes() > SEND_QUEUE_HIGH_WATERMARK) {
        s.nonKeyframeDrops++;
        time_t now = time(nullptr);
        if (now - s.lastNonKeyframeDropLog >= 5) {
            LOG_WARN("ch" << s.videoChn << " RTSP send queue "
                     << s.sendQueueBytes() << "B -- client falling behind, "
                     << s.nonKeyframeDrops
                     << " frames dropped in last 5s");
            s.nonKeyframeDrops = 0;
            s.lastNonKeyframeDropLog = now;
        }
        s.videoGate.gap();
        return true;
    }

    // Strip start code if present.  Regular encoder NALs have no start code
    // (VideoWorker strips them), but injected SEI NALs include 4-byte start
    // codes.  Only strip if we see an exact match.
    const uint8_t *raw = nal.bytes();
    size_t rawLen = nal.size();
    size_t offset = 0;
    if (rawLen >= 4 && raw[0] == 0 && raw[1] == 0 && raw[2] == 0 && raw[3] == 1) {
        offset = 4;
    } else if (rawLen >= 3 && raw[0] == 0 && raw[1] == 0 && raw[2] == 1) {
        offset = 3;
    }
    if (offset >= rawLen) return false;

    const uint8_t *nalData = raw + offset;
    size_t nalLen = rawLen - offset;
    if (nalLen == 0) return false;

    // -- Determine codec from the registered stream -------------------
    bool isH265 = false;
    uint8_t pt = 96;
    for (auto &ve : videoStreams_) {
        if (ve.chn == s.videoChn) {
            isH265 = (ve.config.codec == "H265");
            break;
        }
    }

    // -- Timestamp -- delegated to updateVideoTimestamp()
    updateVideoTimestamp(s, nal, nalData, nalLen, isH265);

    int clientIdx = s.sessionsIndex;
    uint8_t chan  = s.videoInterleavedRtp;
    int fragCount = 0;  // UDP burst pacing counter
    auto output = [&, this, clientIdx, chan](const uint8_t *pkt, size_t len) -> bool {
        return sendRtpPacket(*sessions_[clientIdx], chan, pkt, len,
                             sessions_[clientIdx]->videoRtpSock,
                             sessions_[clientIdx]->videoClientRtpPort,
                             &fragCount);
    };

    // -- Prepend SPS/PPS before first non-config NAL -------------------
    if (s.videoChn >= 0 &&
        s.videoChn < NUM_VIDEO_CHANNELS && global_video[s.videoChn]) {
        auto &vs = global_video[s.videoChn];
        std::lock_guard<std::mutex> lock(vs->codec_config_mutex);

        // Determine NAL type for this frame
        bool isSps = false, isPps = false, isVps = false;
        if (nalLen > 0) {
            if (isH265 && nalLen >= 2) {
                uint8_t t = (nalData[0] >> 1) & 0x3F;
                isVps = (t == 32); isSps = (t == 33); isPps = (t == 34);
            } else {
                uint8_t t = nalData[0] & 0x1F;
                isSps = (t == 7); isPps = (t == 8);
            }
        }

        // Detect SPS/PPS changes (e.g. after day/night reconfig) and
        // re-send config so the client decoder stays in sync.
        auto simpleHash = [](const uint8_t *d, size_t n) -> uint32_t {
            // FNV-1a 32-bit
            uint32_t h = 0x811C9DC5u;
            for (size_t i = 0; i < n; i++) {
                h ^= d[i];
                h *= 0x01000193u;
            }
            return h;
        };
        uint32_t curSpsHash = vs->have_sps ? simpleHash(vs->latest_sps.data(), vs->latest_sps.size()) : 0;
        uint32_t curPpsHash = vs->have_pps ? simpleHash(vs->latest_pps.data(), vs->latest_pps.size()) : 0;

        // Inline SPS/PPS: update our tracking so we know config changed.
        // Only flag as a reconfigure when we've already seen a full codec
        // config for this session.  On the initial connection spsHash and
        // ppsHash are both zero --- that's the session learning the codec,
        // not a mid-stream reconfiguration that would invalidate the SDP.
        //
        // NOTE: we intentionally do NOT set codecConfigSent here.
        // The inline SPS/PPS are sent as standalone RTP NALs (below),
        // but the definitive delivery happens when they are prepended
        // before the first IDR frame.  Letting codecConfigSent remain
        // false until the prepend block runs ensures the client always
        // gets SPS/PPS both standalone and prepended on initial connect.
        if (isSps || isPps || isVps) {
            bool hadConfig = (s.spsHash != 0 || s.ppsHash != 0);
            if (hadConfig && (curSpsHash != s.spsHash || curPpsHash != s.ppsHash)) {
                s.spsChanged = true;
            }
            s.spsHash = curSpsHash;
            s.ppsHash = curPpsHash;
            // codecConfigSent intentionally not set here --- see comment above
        }

        bool configChanged = (!s.codecConfigSent) || s.spsChanged;

        LOG_DDEBUG("ch" << s.videoChn << " codecConfig: have_sps=" << vs->have_sps
                 << " have_pps=" << vs->have_pps
                 << " sps_size=" << vs->latest_sps.size()
                 << " pps_size=" << vs->latest_pps.size()
                 << " configSent=" << s.codecConfigSent
                 << " configChanged=" << configChanged);

        if (!isSps && !isPps && !isVps && vs->have_sps && vs->have_pps && configChanged) {
            LOG_INFO("ch" << s.videoChn << " prepending SPS/PPS to frame"
                     << (s.spsChanged ? " (re-config detected)" : ""));
            if (isH265) {
                if (vs->have_vps && !vs->latest_vps.empty()) {
                    if (!packetizeH265(vs->latest_vps.data(), vs->latest_vps.size(),
                                       false, false, pt, s.videoRtp, output))
                        return false;
                }
                if (!packetizeH265(vs->latest_sps.data(), vs->latest_sps.size(),
                                    false, false, pt, s.videoRtp, output))
                    return false;
                if (!packetizeH265(vs->latest_pps.data(), vs->latest_pps.size(),
                                    false, false, pt, s.videoRtp, output))
                    return false;
            } else {
                if (!packetizeH264(vs->latest_sps.data(), vs->latest_sps.size(),
                                    false, false, pt, s.videoRtp, output))
                    return false;
                if (!packetizeH264(vs->latest_pps.data(), vs->latest_pps.size(),
                                    false, false, pt, s.videoRtp, output))
                    return false;
            }
            s.codecConfigSent = true;
            s.videoGate.gap();
            s.spsChanged = false;
        } else if (isSps || isPps || isVps) {
            // inline path already updated hashes above
            (void)0;
        }
    }

    // -- Keyframe gate: a new viewer, one that has missed video and one
    // that was just sent new codec config get no picture data until the next
    // keyframe, so nothing is sent without its reference pictures.
    if (!s.videoGate.admit(nalData, nalLen, isH265))
        return true;

    // -- Packetize ------------------------------------------------------
    bool ok;
    if (isH265) {
        ok = packetizeH265(nalData, nalLen,
                           nal.is_frame_start, nal.is_frame_end,
                           pt, s.videoRtp, output);
    } else {
        ok = packetizeH264(nalData, nalLen,
                           nal.is_frame_start, nal.is_frame_end,
                           pt, s.videoRtp, output);
    }

    // -- Initial burst pacing -------------------------------------------
    // The first few frames after PLAY arrive in a tight burst (SPS/PPS
    // at tsapprox0, IDR at tsapprox1, P-frames at tsapprox2-8).  Without pacing, the
    // client's jitter buffer overflows and ffmpeg reports "max delay
    // reached" followed by "RTP: missed N packets".  A 20 ms inter-frame
    // gap for the first 8 frames spreads the startup burst over ~160 ms,
    // giving the jitter buffer time to drain between frames.
    if (nal.is_frame_start && s.videoFrameCount > 0 && s.videoFrameCount < 9)
        usleep(20000);

    return ok;
}

// -- RTP sending (audio) ----------------------------------------------------

bool RtspServer::sendAudioFrame(Session &s, const AudioFrame &af) {
    if (s.fd < 0 || af.data.empty()) return true;

    // Drop pre-session audio frames (captured before first video frame).
    // These accumulate in the tap during encoder startup and would flood the
    // stream with PTS=0 frames followed by a sudden jump to real PTS.
    if (s.startAnchor.tv_sec != 0 &&
        (af.time.tv_sec < s.startAnchor.tv_sec ||
         (af.time.tv_sec == s.startAnchor.tv_sec &&
          af.time.tv_usec < s.startAnchor.tv_usec))) {
        return true;
    }

    // Skip frames with zero timestamp: the IMP audio driver may produce
    // frames with timeStamp=0 for the first few captures after enable.
    // Using such a frame as the timestamp anchor causes a catastrophic
    // RTP timestamp jump (0 -> millions of units) when the driver later
    // delivers frames with real timestamps, which triggers DTS
    // discontinuity errors and buffering resets in clients like mpv.
    if (af.time.tv_sec == 0 && af.time.tv_usec == 0) {
        return true;
    }

    // Read codec from audio config
    std::string codec = "AAC";
    int sampleRate = 16000;
    int channels = 1;
    uint8_t pt = 97;
    if (!audioStreams_.empty()) {
        codec = audioStreams_[0].config.codec;
        sampleRate = audioStreams_[0].config.sampleRate;
        channels = audioStreams_[0].config.channels;
        pt = static_cast<uint8_t>(audioStreams_[0].config.payloadType);
        // OPUS RTP clock must be 48000 regardless of hardware rate
        if (codec == "OPUS") sampleRate = 48000;
    }

    static int logOnce = 0;
    if (logOnce == 0) {
        LOG_INFO("Audio codec=" << codec << " rate=" << sampleRate
                 << " pt=" << static_cast<int>(pt)
                 << " len=" << af.data.size());
        logOnce = 1;
    }

    // RTP timestamp: relative to session-start anchor
    {
        int64_t dtUs = (static_cast<int64_t>(af.time.tv_sec) -
                        static_cast<int64_t>(s.startAnchor.tv_sec)) * 1000000LL
                     + (static_cast<int64_t>(af.time.tv_usec) -
                        static_cast<int64_t>(s.startAnchor.tv_usec));
        // Anchor on first audio frame's capture time if not already set.
        // Subtract a 1 ms guard band so any frames that were captured
        // slightly before the anchor frame still produce positive offsets
        // instead of backward DTS jumps.
        if (s.audioRtp.timestamp == 0 && s.startAnchor.tv_sec == 0 && s.startAnchor.tv_usec == 0) {
            s.startAnchor = af.time;
            if (s.startAnchor.tv_usec >= 1000) {
                s.startAnchor.tv_usec -= 1000;
            } else if (s.startAnchor.tv_sec > 0) {
                s.startAnchor.tv_sec -= 1;
                s.startAnchor.tv_usec += 1000000 - 1000;
            }
            dtUs = 1000;
        }
        if (dtUs < 0) dtUs = 0;
        uint32_t new_ts = static_cast<uint32_t>(
            dtUs * static_cast<int64_t>(sampleRate) / 1000000LL);
        // Use CLOCK_MONOTONIC for RTCP SR consistency --- audio capture
        // timestamps (af.time) may not be rebased by the IMP driver to
        // the same clock domain as video imp_ts, so derive the RTCP SR
        // reference from the monotonic clock directly.
        struct timespec mono;
        clock_gettime(CLOCK_MONOTONIC, &mono);
        const int64_t monoUs = static_cast<int64_t>(mono.tv_sec) * 1000000LL +
                               static_cast<int64_t>(mono.tv_nsec) / 1000LL;

        if (s.hasAudioRtpTs) {
            int64_t elapsedUs = s.lastAudioTsUs >= 0 ? monoUs - s.lastAudioTsUs : -1;
            int64_t shiftUs = 0;
            new_ts = followSourceClock(new_ts, s.audioRtp.timestamp,
                                       sampleRate > 0 ? sampleRate : 16000,
                                       elapsedUs, shiftUs);
            if (shiftUs != 0) {
                int64_t a = static_cast<int64_t>(s.startAnchor.tv_sec) * 1000000LL +
                            s.startAnchor.tv_usec + shiftUs;
                s.startAnchor.tv_sec = static_cast<time_t>(a / 1000000LL);
                s.startAnchor.tv_usec = static_cast<suseconds_t>(a % 1000000LL);
                LOG_INFO("audio time base moved by " << shiftUs / 1000
                         << " ms, re-anchored");
            }
        }
        s.audioRtp.timestamp = new_ts;
        s.hasAudioRtpTs = true;
        s.lastAudioTsUs = monoUs;
    }

    int clientIdx = s.sessionsIndex;
    uint8_t chan  = s.audioInterleavedRtp;
    auto output = [&, this, clientIdx, chan](const uint8_t *pkt, size_t len) -> bool {
        return sendRtpPacket(*sessions_[clientIdx], chan, pkt, len,
                             sessions_[clientIdx]->audioRtpSock,
                             sessions_[clientIdx]->audioClientRtpPort,
                             nullptr);  // no UDP pacing for audio
    };

    if (codec == "AAC") {
        return packetizeAAC(af.data.data(), af.data.size(), 0, sampleRate,
                            pt, s.audioRtp, output);
    } else if (codec == "L16") {
        // MIPS is little-endian; RTP L16 payload requires big-endian
        std::vector<uint8_t> be(af.data.size());
        const uint16_t *src = reinterpret_cast<const uint16_t *>(af.data.data());
        uint16_t *dst = reinterpret_cast<uint16_t *>(be.data());
        size_t n = af.data.size() / 2;
        for (size_t i = 0; i < n; i++)
            dst[i] = (src[i] >> 8) | (src[i] << 8);
        int sampleBytes = channels * 2; // 16-bit per sample per channel
        return packetizeL16(be.data(), be.size(), sampleBytes,
                            pt, s.audioRtp, output);
    } else {
        // PCMU, PCMA, OPUS --- raw payload
        return sendOne(af.data.data(), af.data.size(), pt,
                       /*marker*/ true, s.audioRtp, output);
    }
}

// -- TCP interleaved framing ------------------------------------------------

void RtspServer::sendInterleaved(int fd, uint8_t channel,
                                 const uint8_t *data, size_t len) {
    // Format: $ + channel(1) + length(2, big-endian) + data
    uint8_t hdr[4];
    hdr[0] = '$';
    hdr[1] = channel;
            hdr[2] = static_cast<uint8_t>((len >> 8) & 0xFF);
            hdr[3] = static_cast<uint8_t>(len & 0xFF);

    struct iovec iov[2];
    iov[0].iov_base = hdr;
    iov[0].iov_len  = 4;
    iov[1].iov_base = const_cast<uint8_t *>(data);
    iov[1].iov_len  = len;

    struct msghdr msg{};
    msg.msg_iov    = iov;
    msg.msg_iovlen = 2;
    sendmsg(fd, &msg, MSG_DONTWAIT | MSG_NOSIGNAL);
}

// -- Subtitle text RTP sender -----------------------------------------------

static void sendSubtitleRtp(Session &s,
                            const SubtitleStreamConfig &cfg,
                            const std::string &payload,
                            bool marker) {
    if (s.fd < 0) return;
    if (payload.empty() && !marker) return;

    uint8_t pt = static_cast<uint8_t>(cfg.payloadType);
    size_t payloadLen = payload.size();
    if (payloadLen > 1200) payloadLen = 1200;

    uint32_t rtptime = htonl(s.subtitleRtp.timestamp);
    // timestamp advanced by caller

    std::vector<uint8_t> rtp(12 + payloadLen);
    rtp[0] = 0x80;
    rtp[1] = (marker ? 0x80 : 0x00) | pt;
    rtp[2] = static_cast<uint8_t>((s.subtitleRtp.seq >> 8) & 0xFF);
    rtp[3] = static_cast<uint8_t>(s.subtitleRtp.seq & 0xFF);
    s.subtitleRtp.seq++;
    memcpy(&rtp[4], &rtptime, 4);
    uint32_t ssrc = htonl(s.subtitleRtp.ssrc);
    memcpy(&rtp[8], &ssrc, 4);
    if (payloadLen > 0)
        memcpy(&rtp[12], payload.data(), payloadLen);

    if (s.subtitleTcp) {
        uint8_t buf[1504];
        size_t total = rtp.size() + 4;
        buf[0] = '$';
        buf[1] = s.subtitleInterleavedRtp;
        buf[2] = static_cast<uint8_t>((rtp.size() >> 8) & 0xFF);
        buf[3] = static_cast<uint8_t>(rtp.size() & 0xFF);
        memcpy(buf + 4, rtp.data(), rtp.size());
        ssize_t sent = send(s.fd, buf, total, MSG_DONTWAIT | MSG_NOSIGNAL);
        static int sub_send_err = 0;
        if (sent < 0 && sub_send_err++ < 3)
            LOG_WARN("sendSubtitleRtp: send failed fd=" << s.fd << " err=" << errno);
    } else {
        if (s.subtitleRtpSock >= 0) {
            SockAddr target = s.clientAddr;
            setAddrPort(target, s.subtitleClientRtpPort);
            ssize_t sent = sendto(s.subtitleRtpSock, rtp.data(), rtp.size(),
                                  MSG_DONTWAIT, (sockaddr *)&target,
                                  sizeof(target));
            static int sub_sendto_err = 0;
            if (sent < 0 && sub_sendto_err++ < 3)
                LOG_WARN("sendSubtitleRtp: sendto failed err=" << errno);
        }
    }
}

bool RtspServer::sendSubtitleText(Session &s, const std::string &text) {
    if (s.fd < 0 || text.empty()) return true;
    if (subtitleStreams_.empty()) return true;

    const auto &cfg = subtitleStreams_[0].config;

    LOG_DEBUG("subtitle ch=" << s.videoChn << " tcp=" << s.subtitleTcp
              << " ich=" << (int)s.subtitleInterleavedRtp
              << " len=" << text.size());

    // Format as single line: strip element labels, join values.
    // Collect values, then join with timestamp first if present.
    std::string ts, host, other;
    size_t start = 0;
    while (start < text.size()) {
        size_t end = text.find("\r\n", start);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(start, end - start);
        size_t colon = line.find(':');
        if (colon != std::string::npos && colon + 1 < line.size()) {
            std::string val = line.substr(colon + 1);
            if (line.compare(0, colon, "clock") == 0)
                ts = val;
            else if (line.compare(0, colon, "host") == 0)
                host = val;
            else if (!val.empty())
                other += (other.empty() ? "" : " ") + val;
        }
        start = end + 2;
        if (start >= text.size()) break;
    }
    std::string doc = ts;
    if (!host.empty()) doc += (doc.empty() ? "" : " ") + host;
    if (!other.empty()) doc += (doc.empty() ? "" : " ") + other;

    sendSubtitleRtp(s, cfg, doc, true);         // M=1: text event
    s.subtitleRtp.timestamp += 90000;            // advance after send
    return true;
}

// -- RTCP Sender Report ------------------------------------------------------

void RtspServer::sendRtcpSr(Session &s) {
    if (s.fd < 0) return;
    // Backchannel-only sessions have no RTP streams to report on.
    if (s.backchannel && s.videoChn < 0 && !s.hasAudio) return;

    // Establish the session NTP anchor once: wall-clock NTP paired with
    // CLOCK_MONOTONIC.  SR NTP values then advance on the monotonic
    // timeline so NTP daemon clock steps can never shift the mapping.
    struct timespec mono;
    clock_gettime(CLOCK_MONOTONIC, &mono);
    int64_t monoNowUs = static_cast<int64_t>(mono.tv_sec) * 1000000LL +
                        static_cast<int64_t>(mono.tv_nsec) / 1000LL;
    if (s.ntpAnchorMonoUs < 0) {
        s.ntpAnchor = simple_rtsp::ntpTimestamp();
        s.ntpAnchorMonoUs = monoNowUs;
    }
    // NTP 32.32 value at a given monotonic-domain microsecond instant.
    auto ntpAt = [&s](int64_t tsUs) -> uint64_t {
        int64_t d = tsUs - s.ntpAnchorMonoUs; // may be slightly negative
        int64_t whole = d / 1000000LL;
        int64_t rem = d - whole * 1000000LL;  // same sign as d
        int64_t off = whole * 4294967296LL + (rem * 4294967296LL) / 1000000LL;
        return s.ntpAnchor + static_cast<uint64_t>(off);
    };

    // Pair each stream's SR with the NTP time OF ITS LAST RTP TIMESTAMP
    // (not "now"): the RTP ts field below is the last packet's ts, and a
    // stale ts paired with a fresh NTP skews the mapping by up to one
    // frame interval per SR, wobbling receiver PTS backwards.
    uint64_t ntp = ntpAt(s.lastVideoTsUs >= 0 ? s.lastVideoTsUs : monoNowUs);
    uint32_t ntpMsw = htonl(static_cast<uint32_t>(ntp >> 32));
    uint32_t ntpLsw = htonl(static_cast<uint32_t>(ntp & 0xFFFFFFFF));
    uint64_t antp = ntpAt(s.lastAudioTsUs >= 0 ? s.lastAudioTsUs : monoNowUs);
    uint32_t antpMsw = htonl(static_cast<uint32_t>(antp >> 32));
    uint32_t antpLsw = htonl(static_cast<uint32_t>(antp & 0xFFFFFFFF));
    uint8_t rtcp[28] = {};
    rtcp[0] = 0x80; rtcp[1] = 200;
    rtcp[2] = 0; rtcp[3] = 6;

    uint32_t vsrc = htonl(s.videoRtp.ssrc);
    memcpy(rtcp + 4, &vsrc, 4);
    memcpy(rtcp + 8, &ntpMsw, 4);
    memcpy(rtcp + 12, &ntpLsw, 4);
    uint32_t vts = htonl(s.videoRtp.timestamp);
    memcpy(rtcp + 16, &vts, 4);
    rtcp[23] = 1; rtcp[27] = 1;

    if (!s.tcpInterleaved) {
        // UDP: send via UDP sockets
        SockAddr target = s.clientAddr;
        if (s.videoSetupUrl[0] != '\0') {
            setAddrPort(target, s.videoClientRtcpPort);
            sendto(s.videoRtcpSock, rtcp, sizeof(rtcp), MSG_DONTWAIT,
                   (sockaddr *)&target, sizeof(target));
        }
        if (s.hasAudio) {
            uint32_t asrc = htonl(s.audioRtp.ssrc);
            memcpy(rtcp + 4, &asrc, 4);
            memcpy(rtcp + 8, &antpMsw, 4);
            memcpy(rtcp + 12, &antpLsw, 4);
            uint32_t ats = htonl(s.audioRtp.timestamp);
            memcpy(rtcp + 16, &ats, 4);
            setAddrPort(target, s.audioClientRtcpPort);
            sendto(s.audioRtcpSock, rtcp, sizeof(rtcp), MSG_DONTWAIT,
                   (sockaddr *)&target, sizeof(target));
        }
    } else {
        // TCP interleaved: queue through same path as RTP data so
        // EAGAIN is handled by the drain loop instead of silently
        // dropping the SR.  Each RTCP frame is 32 bytes (4+28).
        auto queueTc = [&](uint8_t ch, const uint8_t *data, size_t len) {
            uint8_t buf[1504];
            buf[0] = '$';
            buf[1] = ch;
            buf[2] = static_cast<uint8_t>((len >> 8) & 0xFF);
            buf[3] = static_cast<uint8_t>(len & 0xFF);
            memcpy(buf + 4, data, len);
            size_t total = len + 4;
            ssize_t sn = send(s.fd, buf, total,
                             MSG_DONTWAIT | MSG_NOSIGNAL);
            if (sn == static_cast<ssize_t>(total)) return;
            // Partial or EAGAIN: enqueue for retry
            size_t sent = (sn > 0) ? static_cast<size_t>(sn) : 0;
            size_t remain = total - sent;
            if (s.sendQueueBytes() + remain > 1024 * 1024) return; // drop
            s.sendQueue.insert(s.sendQueue.end(), buf + sent, buf + total);
        };
        if (s.videoSetupUrl[0] != '\0')
            queueTc(s.videoInterleavedRtcp, rtcp, 28);
        if (s.hasAudio) {
            uint32_t asrc = htonl(s.audioRtp.ssrc);
            memcpy(rtcp + 4, &asrc, 4);
            memcpy(rtcp + 8, &antpMsw, 4);
            memcpy(rtcp + 12, &antpLsw, 4);
            uint32_t ats = htonl(s.audioRtp.timestamp);
            memcpy(rtcp + 16, &ats, 4);
            queueTc(s.audioInterleavedRtcp, rtcp, 28);
        }
    }
}

// -- Session timeouts -------------------------------------------------------

void RtspServer::checkSessionTimeouts() {
    time_t now = time(nullptr);
    // rtsp.session_reclaim bounds both an idle session and one that is
    // connected but not draining its send queue.  0 keeps the idle default.
    time_t timeout = (cfg && cfg->rtsp.session_reclaim > 0)
                         ? cfg->rtsp.session_reclaim
                         : 65;

    for (size_t i = 0; i < sessions_.size(); i++) {
        auto &s = sessions_[i];
        if (!s || s->fd < 0) continue;
        if (now - s->lastActivity > timeout) {
            LOG_DEBUG("Session " << s->sessionId << " timed out");
            closeClient(static_cast<int>(i));
            continue;
        }
        if (s->blockedSince != 0 && now - s->blockedSince > timeout) {
            LOG_WARN("Session " << s->sessionId << " not draining for "
                                << (now - s->blockedSince)
                                << "s, reclaiming");
            closeClient(static_cast<int>(i));
        }
    }
}

} // namespace simple_rtsp
