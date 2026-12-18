#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "naim/control/interaction/interaction_dispatch_queue.h"

namespace naim::controller {

// The plane of a JSON chat completion request of the controller plane API.
inline std::optional<std::string> InteractionDispatchJsonPlane(std::string_view method,
                                                               std::string_view path) {
  constexpr std::string_view prefix = "/api/v1/planes/";
  constexpr std::string_view suffix = "/interaction/chat/completions";
  if (method != "POST" || !path.starts_with(prefix) || !path.ends_with(suffix) ||
      path.size() <= prefix.size() + suffix.size())
    return std::nullopt;
  const auto plane = path.substr(prefix.size(), path.size() - prefix.size() - suffix.size());
  if (plane.size() > 128 || plane.find('/') != std::string_view::npos)
    return std::nullopt;
  return std::string(plane);
}

}  // namespace naim::controller
