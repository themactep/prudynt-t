#pragma once

#include <mutex>

// Lazy worker starts hold enter()'s lock until the worker is running.
// block() waits for a start in progress and refuses new ones until allow().
class StartGate {
public:
  std::unique_lock<std::mutex> enter() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (!allowed_)
      lock.unlock();
    return lock;
  }

  void block() {
    std::lock_guard<std::mutex> lock(mutex_);
    allowed_ = false;
  }

  void allow() {
    std::lock_guard<std::mutex> lock(mutex_);
    allowed_ = true;
  }

private:
  std::mutex mutex_;
  bool allowed_ = false;
};
