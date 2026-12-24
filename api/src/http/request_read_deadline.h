#pragma once

#include <algorithm>
#include <chrono>

namespace naim::controller {

// Both phase limits start at accept. Progress extends only the idle deadline.
class RequestReadDeadline final {
 public:
  using Time = std::chrono::steady_clock::time_point;

  explicit RequestReadDeadline(Time accepted) : accepted_(accepted), last_progress_(accepted) {}

  Time Until(bool headers_complete) const {
    const auto phase = headers_complete ? std::chrono::seconds(120) : std::chrono::seconds(30);
    return std::min(accepted_ + phase, last_progress_ + std::chrono::seconds(15));
  }

  void Progress(Time now) { last_progress_ = now; }

 private:
  Time accepted_;
  Time last_progress_;
};

}  // namespace naim::controller
