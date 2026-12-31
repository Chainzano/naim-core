#pragma once

#include "naim/control/interaction/interaction_types.h"
#include "naim/control/interaction/interaction_request_payload_support.h"
#include "naim/control/interaction/interaction_model_identity_builder.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/state_json_settings_codecs.h"

namespace naim::controller {
// Default planes support the template thinking switch. Public-v1 also needs
// a parser for the structured private channel. Template support does not
// promise public reasoning summaries or prove model behavior.
inline bool InteractionThinkingSupported(const DesiredState &state) {
  return !state.interaction || state.interaction->response_protocol == "default" ||
         !state.inference.reasoning_parser.empty();
}

inline bool InteractionThinkingEnabled(const DesiredState &state) {
  return state.interaction && state.interaction->thinking_enabled &&
         InteractionThinkingSupported(state);
}

inline std::optional<InteractionValidationError> SelectNamedInteractionProfile(
    PlaneInteractionResolution& resolution, const nlohmann::json& payload) {
  if (!payload.contains("interaction_profile")) return std::nullopt;
  const auto& name = payload.at("interaction_profile");
  if (!name.is_string() || !resolution.desired_state.interaction)
    return InteractionValidationError{
        "interaction_profile_invalid",
        "Select a configured interaction profile"};
  const auto& profiles = resolution.desired_state.interaction->profiles;
  const auto found = profiles.find(name.get<std::string>());
  if (found == profiles.end())
    return InteractionValidationError{"interaction_profile_unknown",
                                      "Interaction profile is not configured"};
  const auto revision =
      ComputeSha256Hex(StateJsonSettingsCodecs::ToJson(found->second).dump());
  if (payload.contains("interaction_profile_revision") &&
      payload.at("interaction_profile_revision") != revision)
    return InteractionValidationError{
        "interaction_profile_changed",
        "Response settings changed; start a new request"};
  auto selected = found->second;
  resolution.desired_state.interaction = std::move(selected);
  resolution.status_payload["interaction_profile"] = name;
  resolution.status_payload["interaction_profile_revision"] = revision;
  return std::nullopt;
}

// Only structured task signals can raise automatic requests. Never classify
// the prompt text or treat a long token allowance as a complex task.
inline bool InteractionNeedsThinking(const nlohmann::json& payload) {
  const auto mode = payload.value("reasoning_mode", nlohmann::json("auto"));
  if (mode != "auto") return mode == "high" || mode == "xhigh";
  if (payload.value("repository_analysis", nlohmann::json{}) == true) return true;
  const auto response = payload.find("response_mode");
  if (response == payload.end() || !response->is_string()) return false;
  const auto form = InteractionRequestPayloadSupport{}.CanonicalResponseMode(
      response->get_ref<const std::string&>());
  return form == "long" || form == "very_long";
}

// Use the selected profile. Simple automatic requests can skip the model's
// minimum reasoning when the engine accepts a zero budget.
inline bool InteractionUsesInstantAuto(const DesiredState& state,
                                       const nlohmann::json& payload) {
  return payload.value("reasoning_mode", nlohmann::json{}) == "auto" &&
         state.inference.runtime_engine == "llama.cpp" &&
         (!state.interaction || state.interaction->response_protocol == "default") &&
         !InteractionThinkingEnabled(state) && !InteractionNeedsThinking(payload);
}

// Deep tasks may use a thinking profile that the operator already exposes.
// Do not change the default profile, or replace a named client selection.
inline std::optional<InteractionValidationError> SelectInteractionProfile(
    PlaneInteractionResolution& resolution, const nlohmann::json& payload) {
  const auto mode = payload.value("reasoning_mode", nlohmann::json{});
  auto& state = resolution.desired_state;
  if (payload.contains("interaction_profile")) {
    if (auto error = SelectNamedInteractionProfile(resolution, payload))
      return error;
  } else if (state.interaction && InteractionNeedsThinking(payload) &&
             !InteractionThinkingEnabled(state)) {
    for (const auto* name : {"thinking", "verification"}) {
      const auto& profiles = state.interaction->profiles;
      const auto it = profiles.find(name);
      if (it == profiles.end() || !it->second.thinking_enabled ||
          (it->second.response_protocol != "default" && state.inference.reasoning_parser.empty()))
        continue;
      nlohmann::json selection{{"interaction_profile", name}};
      if (payload.contains("interaction_profile_revision"))
        selection["interaction_profile_revision"] = payload.at("interaction_profile_revision");
      if (auto error = SelectNamedInteractionProfile(resolution, selection))
        return error;
      break;
    }
  }
  if (mode == "xhigh" && !InteractionThinkingEnabled(state))
    return InteractionValidationError{"thinking_profile_required",
                                      "xhigh requires a thinking-enabled profile"};
  return std::nullopt;
}

// The resolution is captured once for a request, including all tool rounds.
inline nlohmann::json ResponseFeatures(const PlaneInteractionResolution &r) {
  const auto settings =
      r.desired_state.interaction.value_or(InteractionSettings{});
  const bool public_protocol = settings.response_protocol == "public-v1";
  const bool thinking_supported =
      InteractionThinkingSupported(r.desired_state);
  auto feature = [](bool enabled, bool supported, const std::string &reason) {
    return nlohmann::json{{"enabled", enabled},
                          {"supported", supported},
                          {"effective", enabled && supported},
                          {"reason", !supported ? reason
                                     : !enabled ? "disabled_by_plane"
                                                : ""}};
  };
  auto thinking = feature(settings.thinking_enabled, thinking_supported,
                          "reasoning_parser_required");
  // Inkling and Muse still reason at the lowest template effort. This does
  // not grant permission to return reasoning text or summaries.
  if (!settings.thinking_enabled &&
      (r.desired_state.inference.reasoning_parser == "inkling" ||
       runtime::ModelAdapter::DetectFamily(
           InteractionModelIdentityBuilder{}.BuildStatusPreferred(r)) ==
           runtime::ModelFamily::MuseGlimmer)) {
    thinking["effective"] = true;
    thinking["reason"] = "model_minimum_reasoning";
  }
  return {{"response_streaming",
           feature(settings.response_streaming_enabled, true, "")},
          {"action_explanations",
           feature(settings.action_explanations_enabled, public_protocol,
                   "public_protocol_required")},
          {"thinking", std::move(thinking)},
          {"reasoning_summaries",
           feature(settings.reasoning_summaries_enabled,
                   public_protocol && thinking_supported &&
                       settings.thinking_enabled,
                   !public_protocol      ? "public_protocol_required"
                   : !thinking_supported ? "reasoning_parser_required"
                                         : "thinking_required")}};
}
} // namespace naim::controller
