#pragma once
#include "naim/control/interaction/interaction_types.h"
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <map>
#include <string_view>

namespace naim::controller {
// Sets the dispatch class and the dispatch timeout of a request. A person
// (a web or a secured session) is interactive. Only an authenticated,
// plane-scoped service can classify its model work with
// X-Naim-Request-Class: interactive, orchestrator or background; without the
// header its work is background. A caller's prose, body fields or ordinary
// user headers grant no priority.
inline std::optional<InteractionValidationError>
ConfigureInteractionDispatch(const std::map<std::string, std::string> &headers,
                             InteractionRequestContext &context) {
  context.dispatch_timeout_ms = 90000;
  context.dispatch_no_wait = false;
  const bool service = context.owner_kind.starts_with("service_account:") ||
                       context.owner_kind.starts_with("external_subject:");
  context.dispatch_class = service ? InteractionRequestClass::Background
                                   : InteractionRequestClass::Interactive;
  if (!service)
    return std::nullopt;
  std::string kind, timeout;
  unsigned classes = 0, timeouts = 0;
  bool no_wait = false;
  for (const auto &[key, value] : headers) {
    auto name = key;
    for (auto &c : name)
      if (c >= 'A' && c <= 'Z')
        c += 'a' - 'A';
    if (name == "x-naim-request-class") {
      kind = value;
      ++classes;
    }
    if (name == "prefer") {
      std::string_view preferences(value);
      while (!preferences.empty()) {
        const auto comma = preferences.find(',');
        const auto preference = preferences.substr(0, comma);
        const auto first = preference.find_first_not_of(" \t");
        if (first != std::string_view::npos &&
            preference.substr(first, preference.find_last_not_of(" \t") - first + 1) == "wait=0")
          no_wait = true;
        if (comma == std::string_view::npos) break;
        preferences.remove_prefix(comma + 1);
      }
    }
    if (name == "x-naim-request-timeout-ms") {
      timeout = value;
      ++timeouts;
    }
  }
  if (classes > 1 || timeouts > 1 ||
      (classes && kind != "interactive" && kind != "orchestrator" &&
       kind != "background"))
    return InteractionValidationError{"invalid_request_class",
                                      "Invalid model request class", false};
  if (kind == "interactive")
    context.dispatch_class = InteractionRequestClass::Interactive;
  else if (kind == "orchestrator")
    context.dispatch_class = InteractionRequestClass::Orchestrator;
  context.dispatch_no_wait = no_wait && context.dispatch_class == InteractionRequestClass::Background;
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
