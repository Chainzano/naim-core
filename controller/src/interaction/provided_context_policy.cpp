#include "interaction/provided_context_policy.h"

#include <stdexcept>
#include <nlohmann/json.hpp>

namespace naim::controller {

bool ProvidedContextPolicy::IsProvidedOnly(const nlohmann::json& payload) const {
  return payload.is_object() &&
         payload.value("context_mode", nlohmann::json{}) == "provided_only";
}

const std::set<std::string>& ProvidedContextPolicy::Fields() {
  static const std::set<std::string> fields{
      "context_mode", "messages", "model", "temperature", "top_p", "max_tokens",
      "max_completion_tokens", "response_format", "chat_template_kwargs",
      "reasoning_effort", "presence_penalty", "frequency_penalty", "seed", "stop",
      "top_k", "min_p", "repetition_penalty", "structured_outputs",
      "max_continuations", "max_total_completion_tokens", "max_elapsed_time_ms",
      "target_completion_tokens", "interaction_profile", "thinking_budget_tokens",
      "stream", "stream_options", "store", "auto_skills", "web_lookup_disabled"};
  return fields;
}

void ProvidedContextPolicy::Validate(const nlohmann::json& payload) const {
  if (!payload.contains("context_mode")) return;
  if (!IsProvidedOnly(payload))
    throw std::invalid_argument("unsupported context mode");
  for (const auto& item : payload.items()) {
    if (!Fields().contains(item.key()))
      throw std::invalid_argument("provided context has an unsupported field");
  }
  if (payload.value("store", nlohmann::json{}) != false ||
      payload.value("auto_skills", nlohmann::json{}) != false ||
      payload.value("web_lookup_disabled", nlohmann::json{}) != true ||
      !payload.value("stream", nlohmann::json(false)).is_boolean())
    throw std::invalid_argument(
        "provided context requires a stateless request "
        "with automatic context disabled");
  if (payload.contains("stream_options") &&
      (!payload.at("stream_options").is_object() ||
       payload.at("stream_options").size() != 1 ||
       !payload.at("stream_options").contains("include_usage") ||
       !payload.at("stream_options").at("include_usage").is_boolean()))
    throw std::invalid_argument(
        "provided context requires typed stream options");
  if (!payload.value("messages", nlohmann::json{}).is_array() ||
      payload.at("messages").empty())
    throw std::invalid_argument("provided context requires explicit messages");
  for (const auto& message : payload.at("messages")) {
    if (!message.is_object() || message.size() != 2 ||
        !message.contains("role") || !message.contains("content") ||
        !message.at("content").is_string() ||
        (message.at("role") != "system" && message.at("role") != "user" &&
         message.at("role") != "assistant"))
      throw std::invalid_argument(
          "provided context requires text messages "
          "without external context references");
  }
}

nlohmann::json ProvidedContextPolicy::UpstreamFields(const nlohmann::json& payload) const {
  nlohmann::json result = nlohmann::json::object();
  for (const auto& key : Fields()) {
    if (key == "context_mode" || key == "store" || key == "auto_skills" ||
        key == "web_lookup_disabled" || key == "interaction_profile" ||
        key == "max_continuations" || key == "max_total_completion_tokens" ||
        key == "max_elapsed_time_ms" || key == "target_completion_tokens")
      continue;
    if (payload.contains(key)) result[key] = payload.at(key);
  }
  return result;
}

}  // namespace naim::controller
