#pragma once

// A video restart frees the encoder and its OSD while the RTSP and HTTP
// threads may be reading it. The worker publishes and retires the encoder
// under a lock and those threads read the OSD only under it. The worker's own
// reads need no lock: it is the only writer.

#include <mutex>
#include <string>

// Make enc visible to readers.
template <class Encoder>
void osd_publish(std::mutex &m, Encoder *&slot, Encoder *enc) {
  std::lock_guard<std::mutex> lock(m);
  slot = enc;
}

// Take the encoder away from readers. On return no reader is using it, so it
// can be deinit'ed and deleted without the lock.
template <class Encoder> Encoder *osd_retire(std::mutex &m, Encoder *&slot) {
  std::lock_guard<std::mutex> lock(m);
  Encoder *old = slot;
  slot = nullptr;
  return old;
}

// Call fn(osd) under the lock. Empty when there is no encoder or no OSD.
template <class Encoder, class Fn>
std::string osd_read(std::mutex &m, Encoder *const &slot, Fn fn) {
  std::lock_guard<std::mutex> lock(m);
  if (!slot || !slot->osd)
    return {};
  return fn(*slot->osd);
}
