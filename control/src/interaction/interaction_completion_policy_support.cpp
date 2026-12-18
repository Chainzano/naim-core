#include "naim/control/interaction/interaction_completion_policy_support.h"
#include "naim/control/interaction/provided_context_policy.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <sstream>

#include "naim/control/interaction/interaction_request_payload_support.h"
#include "naim/control/interaction/interaction_response_features.h"

namespace naim::controller {

nlohmann::json InteractionCompletionPolicySupport::DescribePolicy(
    const ResolvedInteractionPolicy& resolved) const {
  const auto& policy = resolved.policy;
  return {{"scope", "resolved_session"},
          {"selection_mode", resolved.mode},
          {"response_mode", policy.response_mode},
          {"max_tokens", policy.max_tokens},
          {"max_total_completion_tokens", policy.max_total_completion_tokens},
          {"max_continuations", policy.max_continuations},
          {"max_elapsed_time_ms", policy.max_elapsed_time_ms},
          {"thinking_enabled", policy.thinking_enabled},
          {"thinking_token_budget",
           policy.thinking_token_budget
               ? nlohmann::json(*policy.thinking_token_budget)
               : nlohmann::json(nullptr)},
          {"target_completion_tokens",
           policy.target_completion_tokens
               ? nlohmann::json(*policy.target_completion_tokens)
               : nlohmann::json(nullptr)},
          {"completion_marker_required", policy.require_completion_marker}};
}

namespace {

constexpr int kMaxSegmentTokens = 16384;
constexpr int kMaxTotalCompletionTokens = 32768;

int ClampInteractionPolicyValue(int value, int minimum, int maximum) {
  return std::max(minimum, std::min(value, maximum));
}

std::string TrimCopy(const std::string& value) {
  std::size_t start = 0;
  while (start < value.size() &&
         std::isspace(static_cast<unsigned char>(value[start])) != 0) {
    ++start;
  }
  std::size_t end = value.size();
  while (end > start &&
         std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
    --end;
  }
  return value.substr(start, end - start);
}

bool JsonBoolOr(const nlohmann::json& payload, const std::string& key, bool fallback) {
  return payload.contains(key) && payload.at(key).is_boolean()
             ? payload.at(key).get<bool>()
             : fallback;
}

std::optional<std::string> JsonString(const nlohmann::json& payload, const std::string& key) {
  if (!payload.contains(key) || !payload.at(key).is_string()) {
    return std::nullopt;
  }
  const auto value = TrimCopy(payload.at(key).get<std::string>());
  return value.empty() ? std::optional<std::string>{} : value;
}

std::optional<int> JsonPositiveInt(const nlohmann::json& payload, const std::string& key) {
  if (!payload.contains(key) || !payload.at(key).is_number_integer()) {
    return std::nullopt;
  }
  const int value = payload.at(key).get<int>();
  return value > 0 ? std::optional<int>{value} : std::nullopt;
}

}  // namespace

InteractionCompletionPolicy InteractionCompletionPolicySupport::NormalizeConfiguredPolicy(
    const naim::InteractionSettings::CompletionPolicy& configured_policy) const {
  InteractionCompletionPolicy policy;
  const InteractionRequestPayloadSupport payload_support;
  const std::string normalized_mode =
      payload_support.CanonicalResponseMode(configured_policy.response_mode);
  if (!normalized_mode.empty()) {
    policy.response_mode = normalized_mode;
  }
  policy.max_tokens =
      ClampInteractionPolicyValue(configured_policy.max_tokens, 1, kMaxSegmentTokens);
  if (configured_policy.target_completion_tokens.has_value()) {
    policy.target_completion_tokens = ClampInteractionPolicyValue(
        *configured_policy.target_completion_tokens, 1, kMaxTotalCompletionTokens);
  }
  policy.max_continuations =
      ClampInteractionPolicyValue(configured_policy.max_continuations, 0, 8);
  policy.max_total_completion_tokens = ClampInteractionPolicyValue(
      configured_policy.max_total_completion_tokens,
      policy.max_tokens,
      kMaxTotalCompletionTokens);
  policy.max_elapsed_time_ms = ClampInteractionPolicyValue(
      configured_policy.max_elapsed_time_ms, 1000, 600000);
  if (configured_policy.semantic_goal.has_value()) {
    policy.semantic_goal = TrimCopy(*configured_policy.semantic_goal);
  }
  if (policy.target_completion_tokens.has_value()) {
    policy.max_total_completion_tokens = std::max(
        policy.max_total_completion_tokens,
        *policy.target_completion_tokens);
  }
  policy.require_completion_marker =
      !policy.semantic_goal.empty() ||
      policy.target_completion_tokens.has_value() ||
      policy.response_mode == "long" ||
      policy.response_mode == "very_long";
  return policy;
}

InteractionCompletionPolicy InteractionCompletionPolicySupport::DefaultChatPolicy() const {
  naim::InteractionSettings::CompletionPolicy configured_policy;
  configured_policy.response_mode = "normal";
  configured_policy.max_tokens = 512;
  configured_policy.max_continuations = 0;
  configured_policy.max_total_completion_tokens = 512;
  configured_policy.max_elapsed_time_ms = 30000;
  return NormalizeConfiguredPolicy(configured_policy);
}

InteractionCompletionPolicy InteractionCompletionPolicySupport::ApplyRequestOverrides(
    InteractionCompletionPolicy policy,
    const nlohmann::json& payload) const {
  const InteractionRequestPayloadSupport payload_support;
  if (const auto response_mode = JsonString(payload, "response_mode");
      response_mode.has_value()) {
    policy.response_mode = payload_support.CanonicalResponseMode(*response_mode);
  }
  if (const auto max_tokens = JsonPositiveInt(payload, "max_tokens");
      max_tokens.has_value()) {
    policy.max_tokens = ClampInteractionPolicyValue(*max_tokens, 1, kMaxSegmentTokens);
  }
  if (const auto max_completion_tokens =
          JsonPositiveInt(payload, "max_completion_tokens");
      max_completion_tokens.has_value()) {
    policy.max_tokens = ClampInteractionPolicyValue(
        *max_completion_tokens, 1, kMaxSegmentTokens);
  }
  if (const auto target_completion_tokens =
          JsonPositiveInt(payload, "target_completion_tokens");
      target_completion_tokens.has_value()) {
    policy.target_completion_tokens =
        ClampInteractionPolicyValue(
            *target_completion_tokens, 1, kMaxTotalCompletionTokens);
  }
  if (const auto max_continuations =
          JsonPositiveInt(payload, "max_continuations");
      max_continuations.has_value()) {
    policy.max_continuations =
        ClampInteractionPolicyValue(*max_continuations, 0, 8);
  }
  if (const auto max_total_completion_tokens =
          JsonPositiveInt(payload, "max_total_completion_tokens");
      max_total_completion_tokens.has_value()) {
    policy.max_total_completion_tokens = ClampInteractionPolicyValue(
        *max_total_completion_tokens,
        policy.max_tokens,
        kMaxTotalCompletionTokens);
  }
  if (const auto max_elapsed_time_ms =
          JsonPositiveInt(payload, "max_elapsed_time_ms");
      max_elapsed_time_ms.has_value()) {
    policy.max_elapsed_time_ms =
        ClampInteractionPolicyValue(*max_elapsed_time_ms, 1000, 600000);
  }
  if (const auto semantic_goal = JsonString(payload, "semantic_goal");
      semantic_goal.has_value()) {
    policy.semantic_goal = *semantic_goal;
  }
  if (policy.target_completion_tokens.has_value()) {
    policy.max_total_completion_tokens = std::max(
        policy.max_total_completion_tokens,
        *policy.target_completion_tokens);
  }
  policy.require_completion_marker =
      !policy.semantic_goal.empty() ||
      policy.target_completion_tokens.has_value() ||
      policy.response_mode == "long" ||
      policy.response_mode == "very_long";
  return policy;
}

ResolvedInteractionPolicy InteractionCompletionPolicySupport::ResolvePolicy(
    const naim::DesiredState& desired_state,
    const nlohmann::json& payload) const {
  ResolvedInteractionPolicy resolved;
  const InteractionRequestPayloadSupport payload_support;
  const auto requested_mode = JsonString(payload, "response_mode");
  const std::string normalized_requested_mode =
      requested_mode.has_value()
          ? payload_support.CanonicalResponseMode(*requested_mode)
          : std::string{};
  const bool explicit_long_form =
      normalized_requested_mode == "long" ||
      normalized_requested_mode == "very_long" ||
      payload.contains("target_completion_tokens") ||
      payload.contains("max_continuations") ||
      payload.contains("max_total_completion_tokens") ||
      payload.contains("semantic_goal");
  const bool explicit_repository_analysis =
      JsonBoolOr(payload, "repository_analysis", false);
  const bool structured_output =
      payload.contains("response_format") && payload.at("response_format").is_object() &&
      (payload.at("response_format").value("type", std::string{}) == "json_object" ||
       payload.at("response_format").value("type", std::string{}) == "json_schema");
  resolved.repository_analysis = explicit_repository_analysis;
  resolved.long_form = explicit_long_form;
  const auto finalize_resolved = [&](ResolvedInteractionPolicy current) {
    current.policy = ApplyRequestOverrides(std::move(current.policy), payload);
    current.long_form =
        current.long_form ||
        current.policy.response_mode == "long" ||
        current.policy.response_mode == "very_long" ||
        current.policy.target_completion_tokens.has_value() ||
        !current.policy.semantic_goal.empty();
    current.policy.thinking_enabled =
        InteractionThinkingEnabled(desired_state);
    if (current.policy.thinking_enabled &&
        (!desired_state.interaction ||
         desired_state.interaction->max_prompt_tokens == 0)) {
      current.policy.max_continuations =
          std::max(current.policy.max_continuations, 6);
      current.policy.max_total_completion_tokens =
          std::max(current.policy.max_total_completion_tokens,
                   std::min(kMaxTotalCompletionTokens,
                            std::max(current.policy.max_tokens * 12, 8192)));
      current.policy.max_elapsed_time_ms =
          std::max(current.policy.max_elapsed_time_ms, 300000);
    }
    if (desired_state.interaction &&
        desired_state.interaction->max_prompt_tokens > 0 &&
        desired_state.interaction->completion_policy) {
      const auto& limits = *desired_state.interaction->completion_policy;
      // Named profiles define their segment budget. The legacy 2048-token
      // ceiling must not truncate a profile that explicitly enables thinking.
      const auto requested_tokens =
          JsonPositiveInt(payload, "max_completion_tokens")
              .value_or(JsonPositiveInt(payload, "max_tokens")
                            .value_or(limits.max_tokens));
      current.policy.max_total_completion_tokens =
          std::min({current.policy.max_total_completion_tokens,
                    limits.max_total_completion_tokens,
                    JsonPositiveInt(payload, "max_total_completion_tokens")
                        .value_or(limits.max_total_completion_tokens)});
      current.policy.max_tokens =
          std::min({requested_tokens, limits.max_tokens,
                    current.policy.max_total_completion_tokens});
      current.policy.max_continuations =
          std::min(current.policy.max_continuations, limits.max_continuations);
      if (payload.contains("max_continuations") &&
          payload.at("max_continuations").is_number_integer() &&
          payload.at("max_continuations").get<int>() >= 0) {
        current.policy.max_continuations =
            std::min(current.policy.max_continuations,
                     payload.at("max_continuations").get<int>());
      }
      current.policy.max_elapsed_time_ms = std::min(
          current.policy.max_elapsed_time_ms, limits.max_elapsed_time_ms);
    }
    // A strict JSON response is one atomic document. Concatenating separately
    // schema-constrained continuation responses creates multiple JSON objects
    // and can never satisfy the controller contract.
    if (structured_output) {
      current.policy.max_continuations = 0;
      current.policy.max_total_completion_tokens = current.policy.max_tokens;
      current.policy.require_completion_marker = false;
    }
    if (ProvidedContextPolicy{}.IsProvidedOnly(payload)) {
      // One Head model turn is one backend inference. Continuation belongs to
      // the caller, which retains tool stop reasons and resource accounting.
      current.policy.max_continuations = 0;
      current.policy.require_completion_marker = false;
      current.policy.target_completion_tokens.reset();
      current.policy.semantic_goal.clear();
      current.policy.response_mode = "normal";
      current.long_form = false;
      current.repository_analysis = false;
    }
    return current;
  };
  if (desired_state.interaction.has_value()) {
    const auto& interaction = *desired_state.interaction;
    // Profile budgets bound one configured policy. Supplying a total budget
    // must not select the legacy long-form fallback with zero continuations.
    if (interaction.max_prompt_tokens > 0 && interaction.completion_policy) {
      resolved.policy = NormalizeConfiguredPolicy(*interaction.completion_policy);
      resolved.mode = "profile";
      return finalize_resolved(std::move(resolved));
    }
    const std::string normalized_completion_mode =
        interaction.completion_policy.has_value()
            ? payload_support.CanonicalResponseMode(
                  interaction.completion_policy->response_mode)
            : std::string{};
    if (explicit_repository_analysis && explicit_long_form &&
        interaction.analysis_long_completion_policy.has_value()) {
      resolved.policy = NormalizeConfiguredPolicy(
          *interaction.analysis_long_completion_policy);
      resolved.mode = "analysis-long";
      return finalize_resolved(std::move(resolved));
    }
    if (explicit_repository_analysis && !explicit_long_form &&
        interaction.analysis_completion_policy.has_value()) {
      resolved.policy = NormalizeConfiguredPolicy(
          *interaction.analysis_completion_policy);
      resolved.mode = "analysis-default";
      return finalize_resolved(std::move(resolved));
    }
    if (explicit_long_form && interaction.long_completion_policy.has_value()) {
      resolved.policy = NormalizeConfiguredPolicy(
          *interaction.long_completion_policy);
      resolved.mode = "long";
      return finalize_resolved(std::move(resolved));
    }
    if (!explicit_long_form &&
        interaction.completion_policy.has_value() &&
        normalized_completion_mode != "long" &&
        normalized_completion_mode != "very_long") {
      resolved.policy = NormalizeConfiguredPolicy(
          *interaction.completion_policy);
      resolved.mode = "default";
      return finalize_resolved(std::move(resolved));
    }
    if (explicit_long_form &&
        interaction.completion_policy.has_value() &&
        (normalized_completion_mode == "long" ||
         normalized_completion_mode == "very_long")) {
      resolved.policy = NormalizeConfiguredPolicy(
          *interaction.completion_policy);
      resolved.mode = "long";
      return finalize_resolved(std::move(resolved));
    }
  }
  resolved.policy = DefaultChatPolicy();
  resolved.mode = explicit_repository_analysis
                      ? (explicit_long_form ? "analysis-long-fallback"
                                            : "analysis-default-fallback")
                      : (explicit_long_form ? "long-fallback"
                                            : "default-fallback");
  return finalize_resolved(std::move(resolved));
}

std::string InteractionCompletionPolicySupport::BuildSemanticCompletionInstruction(
    const InteractionCompletionPolicy& policy) const {
  std::ostringstream instruction;
  instruction << "Semantic completion protocol:\n"
              << "- You may need multiple assistant segments to finish this task.\n"
              << "- End the final segment with the exact marker "
              << policy.completion_marker
              << " on its own line only when the task is fully complete.\n"
              << "- If the task is not complete in this segment, do not output the marker.\n"
              << "- For continuation segments, continue exactly where you stopped without repeating prior text unless recap is explicitly requested.\n"
              << "- Respect the user's requested length and scope. Once the requested artifact is complete, stop instead of adding optional extra sections.\n"
              << "- When you have satisfied the user's requested structure and length, emit the marker immediately on its own line and end the response.\n"
              << "- Do not emit tool calls, tool requests, or waiting states in this phase.\n";
  if (!policy.semantic_goal.empty()) {
    instruction << "- Task completion goal: " << policy.semantic_goal << "\n";
  }
  if (policy.target_completion_tokens.has_value()) {
    instruction << "- Aim for at least " << *policy.target_completion_tokens
                << " completion tokens before marking the task complete.\n";
  }
  return instruction.str();
}

std::string InteractionCompletionPolicySupport::BuildContinuationPrompt(
    const InteractionCompletionPolicy& policy,
    bool natural_stop_without_marker,
    const std::string& trailing_excerpt,
    int remaining_completion_tokens) const {
  std::ostringstream prompt;
  if (natural_stop_without_marker) {
    prompt << "Your previous segment stopped before you proved the task was complete. "
           << "If the task is already complete, reply with only "
           << policy.completion_marker
           << ". Otherwise continue exactly where you stopped.";
  } else {
    prompt << "Continue exactly where you stopped.";
  }
  if (!trailing_excerpt.empty()) {
    prompt << " The last visible excerpt from your previous segment was:\n"
           << trailing_excerpt
           << "\nContinue immediately after that excerpt.";
  }
  if (remaining_completion_tokens > 0) {
    prompt << " You have approximately " << remaining_completion_tokens
           << " completion tokens remaining across all future segments.";
    if (remaining_completion_tokens <= policy.max_tokens) {
      prompt << " Finish the remaining required content and conclude in this segment if possible.";
    } else {
      prompt << " Prioritize the remaining required sections and avoid optional expansion.";
    }
  }
  prompt << " Do not repeat prior text. Emit " << policy.completion_marker
         << " on its own line only in the final segment when the task is fully complete."
         << " Do not restart the outline, recap earlier sections, or add extra filler once the requested artifact is complete.";
  return prompt.str();
}

bool InteractionCompletionPolicySupport::SessionReachedTargetLength(
    const InteractionCompletionPolicy& policy,
    int total_completion_tokens) const {
  return !policy.target_completion_tokens.has_value() ||
         total_completion_tokens >= *policy.target_completion_tokens;
}

bool InteractionCompletionPolicySupport::CanCompleteOnNaturalStop(
    const InteractionCompletionPolicy& policy,
    const InteractionSegmentSummary& summary) const {
  if (policy.require_completion_marker) {
    return false;
  }
  return summary.finish_reason != "length" && !TrimCopy(summary.text).empty();
}

bool InteractionCompletionPolicySupport::ShouldTreatLengthAsNaturalStop(
    const InteractionCompletionPolicy& policy,
    const InteractionSegmentSummary& summary) const {
  if (policy.require_completion_marker || policy.response_mode != "normal") {
    return false;
  }
  if (TrimCopy(summary.text).empty()) {
    return false;
  }
  if (summary.finish_reason != "length") {
    return false;
  }
  if (summary.completion_tokens <= 0) {
    return false;
  }
  return summary.completion_tokens < policy.max_tokens;
}

}  // namespace naim::controller
