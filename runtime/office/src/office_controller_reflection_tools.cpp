#include "naim/runtime/office/office_controller_reflection_tools.h"

#include <stdexcept>
#include <utility>

#include "naim/http/controller_http_transport.h"
#include "naim/runtime/office/office_text.h"

namespace naim::office {

OfficeControllerReflectionTools::OfficeControllerReflectionTools(
    OfficeControllerModel::Settings settings)
    : settings_(std::move(settings)) {}

nlohmann::json OfficeControllerReflectionTools::Run(const std::string& tool,
                                                    const nlohmann::json& arguments) {
  const nlohmann::json payload = {{"tool", tool}, {"arguments", arguments}};
  const auto target = ParseControllerEndpointTarget(settings_.controller_url);
  const std::string path = "/api/v1/planes/" + settings_.plane_name + "/reflection";
  const std::vector<std::pair<std::string, std::string>> headers{
      {"Content-Type", "application/json"},
      {"Accept", "application/json"},
      {"Authorization", "Bearer " + settings_.plane_runtime_token},
      {"X-Naim-Plane-Runtime-Role", "office"},
      {"X-Naim-Plane-Runtime-Plane", settings_.plane_name},
      {"X-Naim-Plane-Runtime-Instance", settings_.instance_name},
      {"X-Naim-Plane-Runtime-Node", settings_.node_name},
  };
  const auto response =
      SendControllerHttpRequest(target, "POST", path, payload.dump(), headers, kTimeoutMs);
  const auto body = nlohmann::json::parse(response.body, nullptr, false);
  if (response.status_code < 200 || response.status_code >= 300) {
    const auto message = body.is_object() ? body.value("message", std::string()) : std::string();
    throw std::runtime_error("HTTP " + std::to_string(response.status_code) + ": " +
                             (message.empty() ? Clip(response.body, 400) : message));
  }
  if (body.is_discarded() || !body.is_object()) {
    throw std::runtime_error("the reflection tool returned no JSON object");
  }
  return body;
}

}  // namespace naim::office
