#pragma once
#include "interaction/interaction_dispatch_queue.h"
#include <cstdlib>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string_view>

namespace naim::controller {
inline std::map<std::string, InteractionDispatchMode>
ParseInteractionDispatchPolicy(const std::string &text) {
  const auto data = nlohmann::json::parse(text.empty() ? "{}" : text);
  if (!data.is_object())
    throw std::invalid_argument("Dispatch policy must be a plane map");
  std::map<std::string, InteractionDispatchMode> modes;
  for (const auto &[plane, value] : data.items()) {
    if (plane.empty() || plane.size() > 128 ||
        !std::all_of(plane.begin(), plane.end(), [](unsigned char c) {
          return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '-' || c == '_';
        }))
      throw std::invalid_argument("Invalid dispatch plane");
    if (value == "off")
      modes[plane] = InteractionDispatchMode::Off;
    else if (value == "fifo")
      modes[plane] = InteractionDispatchMode::Fifo;
    else if (value == "interactive_priority")
      modes[plane] = InteractionDispatchMode::InteractivePriority;
    else
      throw std::invalid_argument("Invalid dispatch mode");
  }
  return modes;
}
inline std::shared_ptr<InteractionDispatchQueue>
InteractionDispatchForPlane(const std::string &plane) {
  static const auto queues = [] {
    const char *configured = std::getenv("NAIM_INTERACTION_DISPATCH_POLICY");
    std::map<std::string, std::shared_ptr<InteractionDispatchQueue>> result;
    for (const auto &[name, mode] :
         ParseInteractionDispatchPolicy(configured ? configured : ""))
      if (mode != InteractionDispatchMode::Off)
        result.emplace(name, std::make_shared<InteractionDispatchQueue>(mode));
    return result;
  }();
  const auto found = queues.find(plane);
  return found == queues.end() ? nullptr : found->second;
}

inline std::optional<std::string>
InteractionDispatchJsonPlane(std::string_view method, std::string_view path) {
  constexpr std::string_view prefix = "/api/v1/planes/";
  constexpr std::string_view suffix = "/interaction/chat/completions";
  if (method != "POST" || !path.starts_with(prefix) ||
      !path.ends_with(suffix) || path.size() <= prefix.size() + suffix.size())
    return std::nullopt;
  const auto plane =
      path.substr(prefix.size(), path.size() - prefix.size() - suffix.size());
  if (plane.size() > 128 || plane.find('/') != std::string_view::npos)
    return std::nullopt;
  return std::string(plane);
}
} // namespace naim::controller
