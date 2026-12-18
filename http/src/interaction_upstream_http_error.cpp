#include "naim/http/interaction_upstream_http_error.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <utility>

namespace naim::controller {

InteractionUpstreamHttpError::InteractionUpstreamHttpError(
    int status_code, std::string response_body)
    : std::runtime_error("upstream interaction request failed with status " +
                         std::to_string(status_code)),
      status_code_(status_code >= 400 && status_code < 500 ? status_code : 503),
      code_(status_code_ == 503 ? "upstream_unavailable"
                                : "upstream_request_failed"),
      user_message_(status_code_ == 503
                        ? "upstream interaction service is unavailable"
                        : "upstream interaction request was rejected"),
      retryable_(status_code_ >= 500),
      details_(nlohmann::json::object()) {
  const auto payload = nlohmann::json::parse(response_body, nullptr, false);
  if (!payload.is_object()) {
    return;
  }
  const auto read_string = [](const nlohmann::json& object,
                              const char* key) -> std::optional<std::string> {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) {
      return std::nullopt;
    }
    return it->get<std::string>();
  };
  const auto read_bool = [](const nlohmann::json& object,
                            const char* key) -> std::optional<bool> {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_boolean()) {
      return std::nullopt;
    }
    return it->get<bool>();
  };
  const auto is_safe_identifier = [](const std::string& value,
                                     std::size_t max_size) {
    return !value.empty() && value.size() <= max_size &&
           std::all_of(value.begin(), value.end(), [](unsigned char ch) {
             return (ch >= 'a' && ch <= 'z') ||
                    (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' ||
                    ch == '.';
           });
  };
  const auto read_error_code = [&](const nlohmann::json& object,
                                   const char* key) {
    const auto value = read_string(object, key);
    if (value && is_safe_identifier(*value, 96)) {
      code_ = *value;
    }
  };
  if (payload.contains("error") && payload.at("error").is_string()) {
    read_error_code(payload, "error");
  } else if (payload.contains("error") && payload.at("error").is_object()) {
    const auto& error = payload.at("error");
    read_error_code(error, "code");
    if (const auto retryable = read_bool(error, "retryable")) {
      retryable_ = *retryable;
    }
  }
  if (const auto retryable = read_bool(payload, "retryable")) {
    retryable_ = *retryable;
  }
  if (code_ == "webgateway_request_blocked") {
    user_message_ = "WebGateway policy blocked this browsing request";
  } else if (code_ == "webgateway_required_unavailable") {
    user_message_ = "Required WebGateway evidence is unavailable";
  }

  if (payload.contains("error") && payload.at("error").is_object()) {
    const auto& error = payload.at("error");
    if (error.contains("details") && error.at("details").is_object()) {
      const auto& details = error.at("details");
      for (const auto* field : {"prompt_tokens", "max_prompt_tokens",
                                "max_model_len", "max_tokens"})
        if (details.contains(field) && details.at(field).is_number_integer() &&
            details.at(field).get<std::int64_t>() >= 0)
          details_[field] = details.at(field);
    }
  }

  const auto copy_webgateway_evidence = [&](const nlohmann::json& source) {
    if (!source.is_object()) {
      return;
    }
    nlohmann::json evidence = nlohmann::json::object();
    constexpr std::array<const char*, 6> kStringFields = {
        "mode", "mode_source", "session_backend",
        "decision", "reason", "lookup_state"};
    constexpr std::array<const char*, 9> kBoolFields = {
        "plane_enabled", "ready", "rendered_browser_enabled",
        "rendered_browser_ready", "login_enabled", "toggle_only",
        "lookup_attempted", "lookup_required", "evidence_attached"};
    for (const char* key : kStringFields) {
      if (const auto value = read_string(source, key);
          value && is_safe_identifier(*value, 128)) {
        evidence[key] = *value;
      }
    }
    for (const char* key : kBoolFields) {
      if (const auto value = read_bool(source, key)) {
        evidence[key] = *value;
      }
    }
    if (!evidence.empty()) {
      details_["webgateway"] = std::move(evidence);
    }
  };
  if (payload.contains("error") && payload.at("error").is_object()) {
    const auto& error = payload.at("error");
    if (error.contains("details") && error.at("details").is_object() &&
        error.at("details").contains("webgateway")) {
      copy_webgateway_evidence(error.at("details").at("webgateway"));
    }
  }
  if (payload.contains("webgateway")) {
    copy_webgateway_evidence(payload.at("webgateway"));
  }
}

int InteractionUpstreamHttpError::status_code() const noexcept {
  return status_code_;
}

const std::string& InteractionUpstreamHttpError::code() const noexcept {
  return code_;
}

const std::string& InteractionUpstreamHttpError::user_message() const noexcept {
  return user_message_;
}

bool InteractionUpstreamHttpError::retryable() const noexcept {
  return retryable_;
}

const nlohmann::json& InteractionUpstreamHttpError::details() const noexcept {
  return details_;
}

}  // namespace naim::controller
