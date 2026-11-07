#pragma once
#include "interaction/interaction_types.h"
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <map>
#include <string_view>

namespace naim::controller {
inline std::optional<InteractionValidationError>
ConfigureInteractionDispatch(const std::map<std::string, std::string> &headers,
                             InteractionRequestContext &context) {
  context.interactive_dispatch = false;
  context.dispatch_timeout_ms = 90000;
  // Only an authenticated, plane-scoped service can classify model work.
  // A caller's prose, body fields or ordinary user headers grant no priority.
  if (!context.owner_kind.starts_with("service_account:") &&
      !context.owner_kind.starts_with("external_subject:"))
    return std::nullopt;
  std::string kind, timeout;
  unsigned classes = 0, timeouts = 0;
  for (const auto &[key, value] : headers) {
    auto name = key;
    for (auto &c : name)
      if (c >= 'A' && c <= 'Z')
        c += 'a' - 'A';
    if (name == "x-naim-request-class") {
      kind = value;
      ++classes;
    }
    if (name == "x-naim-request-timeout-ms") {
      timeout = value;
      ++timeouts;
    }
  }
  if (classes > 1 || timeouts > 1 ||
      (classes && kind != "interactive" && kind != "background"))
    return InteractionValidationError{"invalid_request_class",
                                      "Invalid model request class", false};
  context.interactive_dispatch = kind == "interactive";
  if (timeouts) {
    std::uint64_t ms = 0;
    const auto parsed =
        std::from_chars(timeout.data(), timeout.data() + timeout.size(), ms);
    if (parsed.ec != std::errc{} ||
        parsed.ptr != timeout.data() + timeout.size() || !ms)
      return InteractionValidationError{"invalid_request_timeout",
                                        "Invalid model request timeout", false};
    context.dispatch_timeout_ms =
        static_cast<int>(std::min<std::uint64_t>(ms, 180000));
  }
  return std::nullopt;
}
} // namespace naim::controller
