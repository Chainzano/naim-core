#include "naim/runtime/office/office_controller_model.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

#include "naim/http/controller_http_transport.h"
#include "naim/runtime/office/office_text.h"

namespace naim::office {

namespace {

using nlohmann::json;

// The queue wait limit of the controller dispatch.
constexpr int kDispatchWaitMs = 180000;

std::string ContentText(const json& content) {
  if (content.is_string()) {
    return content.get<std::string>();
  }
  std::string text;
  if (content.is_array()) {
    for (const auto& part : content) {
      if (part.is_object() && part.value("type", std::string()) == "text") {
        text += part.value("text", std::string());
      }
    }
  }
  return text;
}

// The code and message of a controller error. The error object comes after the
// plane status fields, so the start of the body does not show it.
std::string ErrorText(const json& body, const std::string& raw) {
  if (body.is_object() && body.contains("error") && body.at("error").is_object()) {
    const auto& error = body.at("error");
    return error.value("code", std::string()) + ": " + error.value("message", std::string());
  }
  return Clip(raw, 400);
}

}  // namespace

OfficeControllerModel::OfficeControllerModel(Settings settings) : settings_(std::move(settings)) {}

json OfficeControllerModel::ExtractObject(const std::string& text) {
  auto parsed = json::parse(text, nullptr, false);
  if (!parsed.is_discarded() && parsed.is_object()) {
    return parsed;
  }
  const auto begin = text.find('{');
  const auto end = text.rfind('}');
  if (begin == std::string::npos || end == std::string::npos || end <= begin) {
    return nullptr;
  }
  parsed = json::parse(text.substr(begin, end - begin + 1), nullptr, false);
  return !parsed.is_discarded() && parsed.is_object() ? parsed : json(nullptr);
}

json OfficeControllerModel::BuildPayload(const json& messages, int max_tokens,
                                         const json& response_format) {
  return {{"context_mode", "provided_only"},
          {"store", false},
          {"web_lookup_disabled", true},
          {"messages", messages},
          {"max_tokens", max_tokens},
          {"temperature", 0.2},
          {"stream", false},
          {"response_format", response_format}};
}

OfficeModelReply OfficeControllerModel::Complete(const json& messages,
                                                 const std::string& request_class,
                                                 int max_tokens, const json& response_format) {
  const auto payload = BuildPayload(messages, max_tokens, response_format);
  const auto target = ParseControllerEndpointTarget(settings_.controller_url);
  const std::string path =
      "/api/v1/planes/" + settings_.plane_name + "/interaction/chat/completions";
  const std::vector<std::pair<std::string, std::string>> headers{
      {"Content-Type", "application/json"},
      {"Accept", "application/json"},
      {"Authorization", "Bearer " + settings_.plane_runtime_token},
      {"X-Naim-Plane-Runtime-Role", "office"},
      {"X-Naim-Plane-Runtime-Plane", settings_.plane_name},
      {"X-Naim-Plane-Runtime-Instance", settings_.instance_name},
      {"X-Naim-Plane-Runtime-Node", settings_.node_name},
      {"X-Naim-Request-Class", request_class},
      {"X-Naim-Request-Timeout-Ms",
       std::to_string(std::min(kDispatchWaitMs, settings_.timeout_ms))},
  };
  const auto response = SendControllerHttpRequest(target, "POST", path, payload.dump(), headers,
                                                  settings_.timeout_ms);
  const auto body = json::parse(response.body, nullptr, false);
  if (response.status_code < 200 || response.status_code >= 300) {
    throw std::runtime_error("model call failed: HTTP " + std::to_string(response.status_code) +
                             ": " + ErrorText(body, response.body));
  }
  if (body.is_discarded() || !body.is_object()) {
    throw std::runtime_error("model call returned no JSON object");
  }
  OfficeModelReply reply;
  if (body.contains("choices") && body.at("choices").is_array() && !body.at("choices").empty()) {
    const auto& message = body.at("choices").at(0).value("message", json::object());
    reply.text = ContentText(message.value("content", json()));
  } else if (body.contains("content")) {
    reply.text = ContentText(body.at("content"));
  }
  const auto usage = body.value("usage", json::object());
  reply.tokens = usage.value("total_tokens",
                             usage.value("prompt_tokens", 0) + usage.value("completion_tokens", 0));
  reply.object = ExtractObject(reply.text);
  return reply;
}

}  // namespace naim::office
