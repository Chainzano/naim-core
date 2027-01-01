#pragma once

#include <algorithm>
#include <chrono>
#include <iostream>
#include <string>
#include <string_view>
#include <syncstream>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/security/crypto_utils.h"

namespace naim {

inline constexpr std::string_view kSchedulingRequestHeader = "X-Naim-Request-Id";

inline bool IsSchedulingRequestId(std::string_view value) {
  return !value.empty() && value.size() <= 128 &&
      std::ranges::all_of(value, [](char ch) {
        return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
               (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' ||
               ch == ':' || ch == '-';
      });
}

inline std::string SchedulingRequestId(std::string_view value) {
  if (IsSchedulingRequestId(value)) return std::string(value);
  return ComputeSha256Hex(RandomTokenBase64(16)).substr(0, 32);
}

inline std::string ReadSchedulingRequestId(
    const std::vector<std::pair<std::string, std::string>>& headers) {
  for (const auto& [key, value] : headers) {
    if (std::ranges::equal(key, kSchedulingRequestHeader, [](char a, char b) {
          const auto lower = [](char ch) {
            return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : ch;
          };
          return lower(a) == lower(b);
        }) && IsSchedulingRequestId(value)) return value;
  }
  return {};
}

inline void LogSchedulingEvent(const nlohmann::json& event) noexcept {
  try {
    std::osyncstream(std::clog) << "[naim-scheduling] " << event.dump() << '\n';
  } catch (...) {
    // An event must never interrupt an admitted request.
  }
}

}  // namespace naim
