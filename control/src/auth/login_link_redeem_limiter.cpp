#include "naim/control/auth/login_link_redeem_limiter.h"

#include <algorithm>

namespace naim::controller {

LoginLinkRedeemLimiter::LoginLinkRedeemLimiter(int max_failures,
                                               std::chrono::seconds window,
                                               std::size_t max_addresses)
    : max_failures_(max_failures), window_(window), max_addresses_(max_addresses) {}

bool LoginLinkRedeemLimiter::Blocked(const std::string &address) {
  std::lock_guard<std::mutex> lock(mutex_);
  Prune(Clock::now());
  const auto found = entries_.find(address);
  return found != entries_.end() && found->second.failures >= max_failures_;
}

void LoginLinkRedeemLimiter::RecordFailure(const std::string &address) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto now = Clock::now();
  Prune(now);
  auto found = entries_.find(address);
  if (found == entries_.end()) {
    // The table has a limit. When it is full, the oldest window goes first.
    if (entries_.size() >= max_addresses_) {
      entries_.erase(std::min_element(
          entries_.begin(), entries_.end(), [](const auto &left, const auto &right) {
            return left.second.window_start < right.second.window_start;
          }));
    }
    found = entries_.emplace(address, Entry{now, 0}).first;
  }
  ++found->second.failures;
}

void LoginLinkRedeemLimiter::Prune(Clock::time_point now) {
  std::erase_if(entries_, [&](const auto &item) {
    return now - item.second.window_start >= window_;
  });
}

}  // namespace naim::controller
