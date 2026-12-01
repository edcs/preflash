#pragma once

#include <chrono>
#include <mutex>
#include <thread>

#include "preflash/net.h"

// A clock the test moves by hand. Sleeping on it returns after a moment, so the radio keeps
// checking and does its timed work as soon as the test moves the time past it.
class SteppedClock {
 public:
  using time_point = std::chrono::steady_clock::time_point;

  void advance(std::chrono::milliseconds d) {
    std::lock_guard<std::mutex> lock(mutex_);
    now_ += d;
  }

  preflash::wifi::Clock clock() {
    return {[this] {
              std::lock_guard<std::mutex> lock(mutex_);
              return now_;
            },
            [](time_point) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }};
  }

 private:
  std::mutex mutex_;
  time_point now_ = time_point(std::chrono::hours(1));
};
