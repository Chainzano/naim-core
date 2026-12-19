#include "naim/core/stop_signal.h"

#include <csignal>
#include <cstdlib>

namespace naim {
namespace {

constexpr std::chrono::milliseconds kStep{100};

volatile std::sig_atomic_t requested = 0;

void Request(int) { requested = 1; }

}  // namespace

StopSignal::StopSignal(std::optional<std::chrono::milliseconds> limit) : limit_(limit) {
  requested = 0;
  std::signal(SIGINT, Request);
  std::signal(SIGTERM, Request);
  watch_ = std::jthread([this](std::stop_token end) { Watch(end); });
}

StopSignal::~StopSignal() {
  std::signal(SIGINT, SIG_DFL);
  std::signal(SIGTERM, SIG_DFL);
}

void StopSignal::Watch(std::stop_token end) {
  while (requested == 0) {
    if (end.stop_requested()) {
      return;
    }
    std::this_thread::sleep_for(kStep);
  }
  stop_.request_stop();
  if (!limit_) {
    return;
  }
  for (auto waited = std::chrono::milliseconds::zero(); waited < *limit_; waited += kStep) {
    if (end.stop_requested()) {
      return;
    }
    std::this_thread::sleep_for(kStep);
  }
  std::_Exit(0);
}

}  // namespace naim
