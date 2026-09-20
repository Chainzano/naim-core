#pragma once

#include "interaction/interaction_service.h"

namespace naim::controller {
// Capabilities use explicit runtime configuration, never a model-name guess.
// The resolution is captured once for a request, including all tool rounds.
inline nlohmann::json ResponseFeatures(const PlaneInteractionResolution &r) {
  const auto settings =
      r.desired_state.interaction.value_or(InteractionSettings{});
  const bool public_protocol = settings.response_protocol == "public-v1";
  const bool thinking_supported =
      !r.desired_state.inference.reasoning_parser.empty();
  auto feature = [](bool enabled, bool supported, const std::string &reason) {
    return nlohmann::json{{"enabled", enabled},
                          {"supported", supported},
                          {"effective", enabled && supported},
                          {"reason", !supported ? reason
                                     : !enabled ? "disabled_by_plane"
                                                : ""}};
  };
  return {{"response_streaming",
           feature(settings.response_streaming_enabled, public_protocol,
                   "public_protocol_required")},
          {"action_explanations",
           feature(settings.action_explanations_enabled, public_protocol,
                   "public_protocol_required")},
          {"thinking", feature(settings.thinking_enabled, thinking_supported,
                               "reasoning_parser_required")},
          {"reasoning_summaries",
           feature(settings.reasoning_summaries_enabled,
                   public_protocol && thinking_supported &&
                       settings.thinking_enabled,
                   !public_protocol      ? "public_protocol_required"
                   : !thinking_supported ? "reasoning_parser_required"
                                         : "thinking_required")}};
}
} // namespace naim::controller
