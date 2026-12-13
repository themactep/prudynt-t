#pragma once

#include <sys/socket.h>
#include <sys/types.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>

namespace simple_rtsp {

// Outgoing bytes of one RTSP TCP connection, in order, written without
// blocking.  Everything sent on the connection must go through here: a reply
// written straight to the socket while an interleaved packet is only partly
// sent lands inside that packet, and the client loses the framing.
//
// RTP packets are sent in batches, since one send() per packet costs more CPU
// than the data on a single core SoC.  The bytes are held in fixed size
// chunks that are freed as they are sent, so the memory held follows the
// bytes waiting.
class SendQueue {
public:
    enum class Status {
        Drained, // nothing left to send
        Blocked, // the socket is full, call flush() again later
        Broken,  // the connection is unusable
    };

    // Gathered bytes that make a flush worthwhile.
    static constexpr size_t BATCH_BYTES = 32 * 1024;
    // One batch plus the packet that completes it fits in one chunk, so a
    // batch gathered in an empty queue goes out in a single send().
    static constexpr size_t CHUNK_BYTES = BATCH_BYTES + 2048;
    // Most reply bytes that may be unsent, two of the largest possible.
    static constexpr size_t MAX_PENDING_REPLY_BYTES = 32 * 1024;

    // Bytes not yet accepted by the kernel.
    size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }
    // Reply bytes still unsent; the cap in appendReply() applies to these.
    size_t pendingReplyBytes() const { return replyBytes_; }
    // Memory held.  Never more than size() plus three chunks.
    size_t capacity() const {
        return (chunks_.size() + (spare_ ? 1 : 0)) * CHUNK_BYTES;
    }

    // True once enough is gathered to be worth a send().  False while the
    // socket is full: retrying is then left to the owner's regular flush().
    bool batchReady() const { return !blocked_ && size() >= BATCH_BYTES; }

    // Queue bytes as they are.  Queues nothing and returns false if that
    // would take the queue above maxBytes.
    bool append(const uint8_t *data, size_t len, size_t maxBytes) {
        if (!fits(len, maxBytes))
            return false;
        push(data, len);
        return true;
    }

    // append() for a reply.  Also refused when more than
    // MAX_PENDING_REPLY_BYTES of replies would then be unsent, however much
    // media is queued: a peer that sends requests and never reads costs little.
    // Only the bytes still unsent count, so the sent prefix is released as
    // the socket takes it.
    bool appendReply(const uint8_t *data, size_t len, size_t maxBytes) {
        if (len > MAX_PENDING_REPLY_BYTES - replyBytes_ ||
            !append(data, len, maxBytes))
            return false;
        replies_.push_back({sent_ + size_, len});
        replyBytes_ += len;
        return true;
    }

    // Queue one interleaved frame (RFC 2326 section 10.12): '$', channel,
    // 16 bit length, packet.  All of it or none of it.
    bool appendInterleaved(uint8_t channel, const uint8_t *packet, size_t len,
                           size_t maxBytes) {
        if (len > 0xFFFF || !fits(len + 4, maxBytes))
            return false;
        const uint8_t header[4] = {'$', channel, static_cast<uint8_t>(len >> 8),
                                   static_cast<uint8_t>(len & 0xFF)};
        push(header, sizeof(header));
        push(packet, len);
        return true;
    }

    // Write as much as the socket takes now.  sendFn(data, len) behaves like
    // send() on a non-blocking socket.
    template <typename SendFn> Status flushWith(SendFn &&sendFn) {
        while (!empty()) {
            const size_t end = chunks_.size() == 1 ? tail_ : CHUNK_BYTES;
            const size_t want = end - head_;
            const ssize_t n = sendFn(
                static_cast<const uint8_t *>(chunks_.front()->bytes + head_),
                want);
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
                return Status::Broken;
            if (n > 0) {
                head_ += static_cast<size_t>(n);
                size_ -= static_cast<size_t>(n);
                noteSent(static_cast<size_t>(n));
                if (head_ == end)
                    dropFront();
            }
            if (n <= 0 || static_cast<size_t>(n) < want) {
                blocked_ = true;
                return Status::Blocked;
            }
        }
        blocked_ = false;
        return Status::Drained;
    }

    Status flush(int fd) {
        return flushWith([fd](const uint8_t *data, size_t len) {
            return ::send(fd, data, len, MSG_DONTWAIT | MSG_NOSIGNAL);
        });
    }

    // Drop everything queued and free the memory.
    void reset() {
        std::deque<std::unique_ptr<Chunk>>().swap(chunks_);
        spare_.reset();
        head_ = tail_ = size_ = 0;
        blocked_ = false;
        replies_.clear();
        replyBytes_ = 0;
    }

private:
    struct Chunk {
        uint8_t bytes[CHUNK_BYTES];
    };

    struct Reply {
        uint64_t end; // sent_ once all of it has gone
        size_t len;   // still unsent
    };

    // Advance the sent counter and release the sent prefix of the replies
    // that are leaving the queue.
    void noteSent(size_t n) {
        sent_ += n;
        while (!replies_.empty()) {
            Reply &r = replies_.front();
            const uint64_t start = r.end - r.len;
            if (r.end <= sent_) {
                replyBytes_ -= r.len;
                replies_.pop_front();
            } else if (start < sent_) {
                const size_t advanced = static_cast<size_t>(sent_ - start);
                replyBytes_ -= advanced;
                r.len -= advanced;
                break;
            } else {
                break;
            }
        }
    }

    bool fits(size_t len, size_t maxBytes) const {
        return len <= maxBytes && size() <= maxBytes - len;
    }

    void push(const uint8_t *data, size_t len) {
        while (len > 0) {
            if (chunks_.empty() || tail_ == CHUNK_BYTES) {
                chunks_.push_back(spare_ ? std::move(spare_)
                                         : std::unique_ptr<Chunk>(new Chunk));
                tail_ = 0;
            }
            const size_t n = std::min(len, CHUNK_BYTES - tail_);
            std::memcpy(chunks_.back()->bytes + tail_, data, n);
            tail_ += n;
            size_ += n;
            data += n;
            len -= n;
        }
    }

    // One sent chunk is kept for the next push, so a viewer that keeps up
    // does not allocate for every picture.
    void dropFront() {
        if (!spare_)
            spare_ = std::move(chunks_.front());
        chunks_.pop_front();
        head_ = 0;
        if (chunks_.empty())
            tail_ = 0;
    }

    std::deque<std::unique_ptr<Chunk>> chunks_;
    std::unique_ptr<Chunk> spare_;
    size_t head_ = 0; // first unsent byte of the front chunk
    size_t tail_ = 0; // bytes used in the back chunk
    size_t size_ = 0;
    uint64_t sent_ = 0;
    bool blocked_ = false;
    std::deque<Reply> replies_; // not yet seen to be fully sent
    size_t replyBytes_ = 0;     // their total length still unsent
};

} // namespace simple_rtsp
