#pragma once

#include <chrono>
#include <cstddef>
#include <map>
#include <mutex>
#include <string>

namespace naim::controller {

// Failed login link attempts from one address before the controller refuses
// more attempts from that address for the rest of the window.
inline constexpr int kLoginLinkMaxFailedAttempts = 10;
inline constexpr int kLoginLinkFailureWindowSeconds = 15 * 60;
inline constexpr std::size_t kLoginLinkMaxTrackedAddresses = 4096;

// Counts the failed login link attempts of each address in a fixed window.
// The auth support service owns one limiter for the controller process.
class LoginLinkRedeemLimiter final {
 public:
  LoginLinkRedeemLimiter(int max_failures, std::chrono::seconds window,
                         std::size_t max_addresses);

  bool Blocked(const std::string &address);
  void RecordFailure(const std::string &address);

 private:
  using Clock = std::chrono::steady_clock;

  struct Entry {
    Clock::time_point window_start;
    int failures = 0;
  };

  void Prune(Clock::time_point now);

  const int max_failures_;
  const std::chrono::seconds window_;
  const std::size_t max_addresses_;
  std::mutex mutex_;
  std::map<std::string, Entry> entries_;
};

}  // namespace naim::controller
