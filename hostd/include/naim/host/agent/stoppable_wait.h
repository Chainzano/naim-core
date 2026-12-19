#pragma once

#include <chrono>
#include <stop_token>

namespace naim::hostd {

class StoppableWait final {
 public:
  // Gives false if the stop came before the end of the time.
  static bool For(std::stop_token stop, std::chrono::milliseconds time);
};

}  // namespace naim::hostd
