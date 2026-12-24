#include "naim/host/app/hostd_controller_transport_support.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "naim/client/http_transport.h"
#include "naim/core/host_protocol_limits.h"

namespace naim::hostd::controller_transport_support {

namespace {

using nlohmann::json;
constexpr int kMaximumControllerHttpTimeoutSeconds = 600;
constexpr std::size_t kDefaultControllerHttpMaxResponseBytes =
    64U * 1024U * 1024U;
constexpr std::size_t kMinimumControllerHttpMaxResponseBytes = 1024U * 1024U;
constexpr std::size_t kMaximumControllerHttpMaxResponseBytes =
    1024U * 1024U * 1024U;

int ControllerHttpTimeoutSeconds() {
  const char* configured =
      std::getenv("NAIM_HOSTD_CONTROLLER_HTTP_TIMEOUT_SECONDS");
  if (configured == nullptr || *configured == '\0') {
    return naim::host_protocol_limits::
        kControllerTransportDefaultTimeoutSeconds;
  }
  try {
    std::size_t parsed_characters = 0;
    const long parsed = std::stol(configured, &parsed_characters);
    if (configured[parsed_characters] != '\0') {
      return naim::host_protocol_limits::
          kControllerTransportDefaultTimeoutSeconds;
    }
    return static_cast<int>(std::clamp(
        parsed,
        1L,
        static_cast<long>(kMaximumControllerHttpTimeoutSeconds)));
  } catch (const std::exception&) {
    return naim::host_protocol_limits::
        kControllerTransportDefaultTimeoutSeconds;
  }
}

std::size_t ControllerHttpMaxResponseBytes() {
  const char* configured =
      std::getenv("NAIM_HOSTD_CONTROLLER_HTTP_MAX_RESPONSE_BYTES");
  if (configured == nullptr || *configured == '\0') {
    return kDefaultControllerHttpMaxResponseBytes;
  }
  if (*configured == '-') {
    return kDefaultControllerHttpMaxResponseBytes;
  }
  try {
    std::size_t parsed_characters = 0;
    const auto parsed = std::stoull(configured, &parsed_characters);
    if (configured[parsed_characters] != '\0') {
      return kDefaultControllerHttpMaxResponseBytes;
    }
    return static_cast<std::size_t>(std::clamp(
        parsed,
        static_cast<unsigned long long>(
            kMinimumControllerHttpMaxResponseBytes),
        static_cast<unsigned long long>(
            kMaximumControllerHttpMaxResponseBytes)));
  } catch (const std::exception&) {
    return kDefaultControllerHttpMaxResponseBytes;
  }
}

naim::client::ControllerAddress CheckedControllerAddress(
    const std::string& controller_url, const std::string& path) {
  constexpr int kLegacyHttpPort = 18080;
  naim::client::ControllerAddress address(Trim(controller_url), kLegacyHttpPort);
  if (address.UsesTls() || address.Host() == "127.0.0.1" || address.Host() == "::1") {
    return address;
  }
  if (path == "/api/v1/hostd/register") {
    throw std::runtime_error(
        "Remote Hostd onboarding requires a trusted HTTPS controller. "
        "Use HTTPS or register the host public key on the controller.");
  }
  const char* allow_http = std::getenv("NAIM_HOSTD_CONTROLLER_ALLOW_HTTP");
  if (allow_http == nullptr || std::string_view(allow_http) != "1") {
    throw std::runtime_error(
        "Remote Hostd requires a trusted HTTPS controller. "
        "Set NAIM_HOSTD_CONTROLLER_ALLOW_HTTP=1 only for a trusted private network.");
  }
  return address;
}

std::string ResponseBodyExcerpt(std::string body) {
  body = Trim(body);
  for (char& ch : body) {
    if (ch == '\n' || ch == '\r' || ch == '\t') {
      ch = ' ';
    }
  }
  constexpr std::size_t kMaxExcerptSize = 240;
  if (body.size() > kMaxExcerptSize) {
    body.resize(kMaxExcerptSize);
  }
  return body;
}

}  // namespace

std::string Trim(const std::string& value) {
  std::size_t start = 0;
  while (start < value.size() && std::isspace(static_cast<unsigned char>(value[start]))) {
    ++start;
  }
  std::size_t end = value.size();
  while (end > start && std::isspace(static_cast<unsigned char>(value[end - 1]))) {
    --end;
  }
  return value.substr(start, end - start);
}

nlohmann::json SendControllerJsonRequest(
    const std::string& controller_url,
    const std::string& method,
    const std::string& path,
    const nlohmann::json& payload,
    const std::map<std::string, std::string>& headers) {
  const auto timeout = std::chrono::seconds(ControllerHttpTimeoutSeconds());
  const char* ca_file = std::getenv("NAIM_HOSTD_CONTROLLER_CA_FILE");
  const naim::client::HttpTransport transport(
      CheckedControllerAddress(controller_url, path),
      {.connect_timeout = timeout,
       .max_response_bytes = ControllerHttpMaxResponseBytes(),
       .ca_file = ca_file == nullptr ? "" : ca_file,
       .idle_timeout = timeout});
  const auto response = transport.Send(
      {.method = method,
       .target = path,
       .body = payload.is_null() ? std::nullopt : std::optional(payload.dump()),
       .headers = headers},
      {});
  json body = json::object();
  if (!response.body.empty()) {
    try {
      body = json::parse(response.body);
    } catch (const std::exception&) {
      if (response.Succeeded()) {
        throw;
      }
    }
  }
  if (!response.Succeeded()) {
    if (body.contains("message") && body["message"].is_string()) {
      throw std::runtime_error(body.value("message", "controller request failed"));
    }
    throw std::runtime_error(
        body.contains("error") && body["error"].is_object()
            ? body["error"].value("message", "controller request failed")
            : "controller request failed with status " + std::to_string(response.status) +
                  (response.body.empty() ? "" : ": " + ResponseBodyExcerpt(response.body)));
  }
  return body;
}

naim::HostAssignment ParseAssignmentPayload(const nlohmann::json& payload) {
  naim::HostAssignment assignment;
  assignment.id = payload.value("id", 0);
  assignment.node_name = payload.value("node_name", std::string{});
  assignment.plane_name = payload.value("plane_name", std::string{});
  assignment.desired_generation = payload.value("desired_generation", 0);
  assignment.attempt_count = payload.value("attempt_count", 0);
  assignment.max_attempts = payload.value("max_attempts", 3);
  assignment.assignment_type = payload.value("assignment_type", std::string{});
  assignment.desired_state_json = payload.value("desired_state_json", std::string{});
  assignment.artifacts_root = payload.value("artifacts_root", std::string{});
  assignment.status =
      naim::ParseHostAssignmentStatus(payload.value("status", std::string("pending")));
  assignment.status_message = payload.value("status_message", std::string{});
  if (payload.contains("progress") && !payload.at("progress").is_null()) {
    assignment.progress_json = payload.at("progress").dump();
  }
  return assignment;
}

nlohmann::json BuildHostObservationPayload(const naim::HostObservation& observation) {
  json payload{
      {"node_name", observation.node_name},
      {"plane_name", observation.plane_name},
      {"applied_generation",
       observation.applied_generation.has_value() ? json(*observation.applied_generation)
                                                  : json(nullptr)},
      {"last_assignment_id",
       observation.last_assignment_id.has_value() ? json(*observation.last_assignment_id)
                                                  : json(nullptr)},
      {"status", naim::ToString(observation.status)},
      {"status_message", observation.status_message},
      {"observed_state_json", observation.observed_state_json},
      {"runtime_status_json", observation.runtime_status_json},
      {"instance_runtime_json", observation.instance_runtime_json},
      {"gpu_telemetry_json", observation.gpu_telemetry_json},
      {"disk_telemetry_json", observation.disk_telemetry_json},
      {"network_telemetry_json", observation.network_telemetry_json},
      {"cpu_telemetry_json", observation.cpu_telemetry_json},
      {"heartbeat_at", observation.heartbeat_at},
  };
  if (observation.roles) {
    payload["roles"] = *observation.roles;
  }
  return payload;
}

nlohmann::json BuildHostTelemetryPayload(const naim::HostTelemetryFrame& frame) {
  return json::parse(naim::SerializeHostTelemetryFrameJson(frame));
}

nlohmann::json BuildDiskRuntimeStatePayload(const naim::DiskRuntimeState& state) {
  return json{
      {"disk_name", state.disk_name},
      {"plane_name", state.plane_name},
      {"node_name", state.node_name},
      {"image_path", state.image_path},
      {"filesystem_type", state.filesystem_type},
      {"loop_device", state.loop_device},
      {"mount_point", state.mount_point},
      {"runtime_state", state.runtime_state},
      {"attached_at", state.attached_at},
      {"mounted_at", state.mounted_at},
      {"last_verified_at", state.last_verified_at},
      {"status_message", state.status_message},
      {"updated_at", state.updated_at},
  };
}

naim::DiskRuntimeState ParseDiskRuntimeStatePayload(const nlohmann::json& payload) {
  naim::DiskRuntimeState state;
  state.disk_name = payload.value("disk_name", std::string{});
  state.plane_name = payload.value("plane_name", std::string{});
  state.node_name = payload.value("node_name", std::string{});
  state.image_path = payload.value("image_path", std::string{});
  state.filesystem_type = payload.value("filesystem_type", std::string{});
  state.loop_device = payload.value("loop_device", std::string{});
  state.mount_point = payload.value("mount_point", std::string{});
  state.runtime_state = payload.value("runtime_state", std::string{});
  state.attached_at = payload.value("attached_at", std::string{});
  state.mounted_at = payload.value("mounted_at", std::string{});
  state.last_verified_at = payload.value("last_verified_at", std::string{});
  state.status_message = payload.value("status_message", std::string{});
  state.updated_at = payload.value("updated_at", std::string{});
  return state;
}

}  // namespace naim::hostd::controller_transport_support
