#pragma once

#include <algorithm>
#include <filesystem>
#include <string>

#include "naim/core/platform_compat.h"

namespace naim {

inline bool IsValidEnvName(const std::string& value) {
  if (value.empty()) {
    return false;
  }
  const auto is_alpha = [](char ch) {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
  };
  const auto is_digit = [](char ch) { return ch >= '0' && ch <= '9'; };
  if (!is_alpha(value.front()) && value.front() != '_') {
    return false;
  }
  for (const char ch : value) {
    if (!is_alpha(ch) && !is_digit(ch) && ch != '_') {
      return false;
    }
  }
  return true;
}

inline bool HasPlaneControl(const std::string& value) {
  return std::ranges::any_of(value, [](unsigned char ch) { return ch < 32 || ch == 127; });
}

inline bool IsPublishAddress(const std::string& host) {
  if (host.empty()) return true;
  in6_addr address{};
  return !HasPlaneControl(host) &&
         (inet_pton(AF_INET, host.c_str(), &address) == 1 ||
          inet_pton(AF_INET6, host.c_str(), &address) == 1);
}

inline bool IsRelativePlanePath(const std::string& value) {
  if (value.empty() || HasPlaneControl(value)) return false;
  const std::filesystem::path path(value);
  return !path.has_root_path() && path.has_filename() &&
         std::ranges::none_of(path, [](const auto& part) { return part == ".." || part == "."; });
}

}  // namespace naim
