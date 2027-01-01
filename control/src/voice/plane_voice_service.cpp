#include "naim/control/voice/plane_voice_service.h"

#include <algorithm>
#include <chrono>

#include "naim/control/host/runtime_proxy_queue.h"
#include "naim/control/interaction/dispatch_execution_telemetry.h"
#include "naim/control/plane/plane_instance_target.h"
#include "naim/security/operator_service_token_reader.h"

namespace naim::controller {

namespace {

using nlohmann::json;

const InstanceSpec* FindVoiceInstance(const DesiredState& desired_state) {
  const auto it = std::find_if(
      desired_state.instances.begin(),
      desired_state.instances.end(),
      [](const InstanceSpec& instance) {
        return instance.role == InstanceRole::VoiceModule;
      });
  if (it == desired_state.instances.end()) {
    return nullptr;
  }
  return &*it;
}

const InstanceSpec* FindVoiceMakerInstance(const DesiredState& desired_state) {
  const auto it = std::find_if(
      desired_state.instances.begin(),
      desired_state.instances.end(),
      [](const InstanceSpec& instance) {
        return instance.role == InstanceRole::VoiceMaker;
      });
  if (it == desired_state.instances.end()) {
    return nullptr;
  }
  return &*it;
}

std::string NormalizeVoicePathSuffix(const std::string& path_suffix) {
  const auto query_start = path_suffix.find('?');
  const auto path = path_suffix.substr(0, query_start);
  const auto query = query_start == std::string::npos ? std::string{} : path_suffix.substr(query_start);
  if (path.empty() || path == "/" || path == "/transcribe") {
    return "/v1/transcribe" + query;
  }
  if (path == "/transcribe/pcm") {
    return "/v1/transcribe/pcm" + query;
  }
  return (path.front() == '/' ? path : "/" + path) + query;
}

std::string NormalizeVoiceMakerPathSuffix(const std::string& path_suffix) {
  if (path_suffix.empty() || path_suffix == "/" || path_suffix == "/synthesize") {
    return "/v1/audio/speech";
  }
  if (path_suffix == "/health" || path_suffix == "/status" ||
      path_suffix == "/v1/status") {
    return path_suffix == "/status" ? "/v1/status" : path_suffix;
  }
  if (path_suffix == "/audio/speech") {
    return "/v1/audio/speech";
  }
  if (path_suffix == "/audio/alignment") {
    return "/v1/audio/alignment";
  }
  if (path_suffix == "/audio/voices") {
    return "/v1/audio/voices";
  }
  if (path_suffix.front() == '/') {
    return path_suffix;
  }
  return "/" + path_suffix;
}

RuntimeResult SendPlaneVoiceRequest(
    const std::string& db_path,
    const std::string& plane_name,
    const ControllerEndpointTarget& target,
    const std::string& feature_name,
    const std::string& policy_name,
    const std::string& method,
    const std::string& path,
    const std::string& body,
    const std::vector<std::pair<std::string, std::string>>& headers) {
  if (!target.route_via_hostd_proxy) {
    auto private_headers = headers;
    if (policy_name == "voice-maker") {
      private_headers.emplace_back("Authorization", "Bearer " +
          naim::security::OperatorServiceTokenReader{}.VoiceForPlane(plane_name));
    }
    return RuntimeResult::Answer(
        SendControllerHttpRequest(target, method, path, body, private_headers));
  }
  RuntimeProxyRequest request;
  request.target = target;
  request.method = method;
  request.path = path;
  request.body = body;
  request.headers = headers;
  request.policy = policy_name;
  request.plane_name = plane_name;
  request.queue_name = feature_name + ":" + plane_name;
  request.request_id = RuntimeProxyRequest::MakeId(feature_name + "-" + plane_name);
  request.subject = "voice runtime";
  request.binary_body = true;
  request.timeout = std::chrono::seconds(120);
  return RuntimeProxyQueue(db_path).Send(request);
}

bool ProbeVoiceTargetOk(
    const std::string& db_path,
    const std::string& plane_name,
    const ControllerEndpointTarget& target) {
  try {
    const auto response =
        SendPlaneVoiceRequest(
            db_path, plane_name, target, "voice-listener", "voice-listener",
            "GET", "/health", "", {}).AsAnswer();
    return response.status_code >= 200 && response.status_code < 300;
  } catch (...) {
    return false;
  }
}

}  // namespace

bool PlaneVoiceService::IsEnabled(const DesiredState& desired_state) const {
  return desired_state.voice_listener.has_value() &&
         desired_state.voice_listener->enabled;
}

std::optional<ControllerEndpointTarget> PlaneVoiceService::ResolveTarget(
    const DesiredState& desired_state) const {
  const auto* voice = FindVoiceInstance(desired_state);
  return voice == nullptr ? std::nullopt : PlaneInstanceTarget::Of(*voice, nodes_);
}

nlohmann::json PlaneVoiceService::BuildStatusPayload(
    const std::string& db_path,
    const DesiredState& desired_state,
    const std::optional<std::string>& plane_state) const {
  const bool enabled = IsEnabled(desired_state);
  const auto* voice_instance = FindVoiceInstance(desired_state);
  const auto target = ResolveTarget(desired_state);
  const bool running_plane = plane_state.has_value() && *plane_state == "running";
  const bool should_probe_runtime =
      enabled && running_plane && target.has_value() && !target->route_via_hostd_proxy;
  const bool ready =
      enabled && running_plane && target.has_value() &&
      (target->route_via_hostd_proxy ||
       ProbeVoiceTargetOk(db_path, desired_state.plane_name, *target));

  std::string reason = "ready";
  if (!enabled) {
    reason = "voice_listener_disabled";
  } else if (!running_plane) {
    reason = "plane_not_running";
  } else if (!target.has_value()) {
    reason = "target_missing";
  } else if (!ready) {
    reason = "target_unreachable";
  }

  nlohmann::json payload = {
      {"status", "ok"},
      {"voice_listener_enabled", enabled},
      {"voice_listener_ready", ready},
      {"reason", reason},
      {"plane_name", desired_state.plane_name},
      {"plane_state", plane_state.has_value() ? nlohmann::json(*plane_state)
                                               : nlohmann::json(nullptr)},
      {"voice_container_name",
       voice_instance != nullptr ? nlohmann::json(voice_instance->name)
                                  : nlohmann::json(nullptr)},
      {"voice_target", target.has_value() ? nlohmann::json(target->raw)
                                           : nlohmann::json(nullptr)},
      {"voice_node_name",
       target.has_value() && !target->node_name.empty()
           ? nlohmann::json(target->node_name)
           : nlohmann::json(nullptr)},
      {"voice_route_mode",
       target.has_value() ? nlohmann::json(target->route_mode)
                           : nlohmann::json(nullptr)},
      {"wake_phrase",
       desired_state.voice_listener.has_value()
           ? nlohmann::json(desired_state.voice_listener->wake_phrase)
           : nlohmann::json(nullptr)},
      {"language",
       desired_state.voice_listener.has_value()
           ? nlohmann::json(desired_state.voice_listener->language)
           : nlohmann::json(nullptr)},
      {"model_mount_path",
       desired_state.voice_listener.has_value()
           ? nlohmann::json(desired_state.voice_listener->model.mount_path)
           : nlohmann::json(nullptr)},
  };

  if (ready && should_probe_runtime) {
    try {
      const auto response = SendPlaneVoiceRequest(
          db_path,
          desired_state.plane_name,
          *target,
          "voice-listener",
          "voice-listener",
          "GET",
          "/health",
          "",
          {}).AsAnswer();
      if (!response.body.empty()) {
        const auto runtime_status = nlohmann::json::parse(response.body, nullptr, false);
        if (runtime_status.is_object()) {
          payload["runtime"] = runtime_status;
        }
      }
    } catch (...) {
    }
  }
  return payload;
}

std::optional<RuntimeResult> PlaneVoiceService::ProxyPlaneVoiceRequest(
    const std::string& db_path,
    const DesiredState& desired_state,
    const std::string& method,
    const std::string& path_suffix,
    const std::string& body,
    const std::vector<std::pair<std::string, std::string>>& headers,
    std::string* error_code,
    std::string* error_message, bool* definitely_not_sent) const {
  if (definitely_not_sent) *definitely_not_sent = true;
  DispatchExecutionTelemetry telemetry(headers, desired_state.plane_name,
      "voice_listener", FindVoiceInstance(desired_state));
  if (!IsEnabled(desired_state)) {
    if (error_code != nullptr) {
      *error_code = "voice_listener_disabled";
    }
    if (error_message != nullptr) {
      *error_message = "voice listener is not enabled for this plane";
    }
    return std::nullopt;
  }
  const auto target = ResolveTarget(desired_state);
  if (!target.has_value()) {
    if (error_code != nullptr) {
      *error_code = "voice_listener_target_missing";
    }
    if (error_message != nullptr) {
      *error_message = "voice listener service target is not available";
    }
    return std::nullopt;
  }

  if (definitely_not_sent) *definitely_not_sent = false;
  try {
    auto result = SendPlaneVoiceRequest(
        db_path,
        desired_state.plane_name,
        *target,
        "voice-listener",
        "voice-listener",
        method,
        NormalizeVoicePathSuffix(path_suffix),
        body,
        headers);
    telemetry.Report(result.status_code(), !result.local());
    return result;
  } catch (const std::exception& error) {
    if (definitely_not_sent) {
      const auto* transport = dynamic_cast<const ControllerTransportError*>(&error);
      *definitely_not_sent = transport && !transport->MayHaveStarted();
    }
    if (error_code != nullptr) {
      *error_code = "voice_listener_upstream_failed";
    }
    if (error_message != nullptr) {
      *error_message = error.what();
    }
    return std::nullopt;
  }
}

bool PlaneVoiceMakerService::IsEnabled(const DesiredState& desired_state) const {
  return desired_state.voice_maker.has_value() &&
         desired_state.voice_maker->enabled;
}

std::optional<ControllerEndpointTarget> PlaneVoiceMakerService::ResolveTarget(
    const DesiredState& desired_state) const {
  const auto* voice = FindVoiceMakerInstance(desired_state);
  return voice == nullptr ? std::nullopt : PlaneInstanceTarget::Of(*voice, nodes_);
}

nlohmann::json PlaneVoiceMakerService::BuildStatusPayload(
    const std::string& db_path,
    const DesiredState& desired_state,
    const std::optional<std::string>& plane_state) const {
  const bool enabled = IsEnabled(desired_state);
  const auto* voice_instance = FindVoiceMakerInstance(desired_state);
  const auto target = ResolveTarget(desired_state);
  const bool running_plane = plane_state.has_value() && *plane_state == "running";
  const bool should_probe_runtime =
      enabled && running_plane && target.has_value() && !target->route_via_hostd_proxy;
  bool ready = enabled && running_plane && target.has_value() && target->route_via_hostd_proxy;
  if (should_probe_runtime) {
    try {
      const auto response = SendPlaneVoiceRequest(
          db_path,
          desired_state.plane_name,
          *target,
          "voice-maker",
          "voice-maker",
          "GET",
          "/health",
          "",
          {}).AsAnswer();
      ready = response.status_code >= 200 && response.status_code < 300;
    } catch (...) {
      ready = false;
    }
  }

  std::string reason = "ready";
  if (!enabled) {
    reason = "voice_maker_disabled";
  } else if (!running_plane) {
    reason = "plane_not_running";
  } else if (!target.has_value()) {
    reason = "target_missing";
  } else if (!ready) {
    reason = "target_unreachable";
  }

  nlohmann::json payload = {
      {"status", "ok"},
      {"voice_maker_enabled", enabled},
      {"voice_maker_ready", ready},
      {"reason", reason},
      {"plane_name", desired_state.plane_name},
      {"plane_state", plane_state.has_value() ? nlohmann::json(*plane_state)
                                               : nlohmann::json(nullptr)},
      {"voice_maker_container_name",
       voice_instance != nullptr ? nlohmann::json(voice_instance->name)
                                  : nlohmann::json(nullptr)},
      {"voice_maker_target", target.has_value() ? nlohmann::json(target->raw)
                                                 : nlohmann::json(nullptr)},
      {"voice_maker_node_name",
       target.has_value() && !target->node_name.empty()
           ? nlohmann::json(target->node_name)
           : nlohmann::json(nullptr)},
      {"voice_maker_route_mode",
       target.has_value() ? nlohmann::json(target->route_mode)
                           : nlohmann::json(nullptr)},
      {"language",
       desired_state.voice_maker.has_value()
           ? nlohmann::json(desired_state.voice_maker->language)
           : nlohmann::json(nullptr)},
      {"format",
       desired_state.voice_maker.has_value()
           ? nlohmann::json(desired_state.voice_maker->output_format)
           : nlohmann::json(nullptr)},
      {"model_mount_path",
       desired_state.voice_maker.has_value()
           ? nlohmann::json(desired_state.voice_maker->model.mount_path)
           : nlohmann::json(nullptr)},
  };

  if (ready && should_probe_runtime) {
    try {
      const auto response = SendPlaneVoiceRequest(
          db_path,
          desired_state.plane_name,
          *target,
          "voice-maker",
          "voice-maker",
          "GET",
          "/v1/status",
          "",
          {}).AsAnswer();
      if (!response.body.empty()) {
        const auto runtime_status = nlohmann::json::parse(response.body, nullptr, false);
        if (runtime_status.is_object()) {
          payload["runtime"] = runtime_status;
        }
      }
    } catch (...) {
    }
  }
  return payload;
}

std::optional<RuntimeResult> PlaneVoiceMakerService::ProxyPlaneVoiceMakerRequest(
    const std::string& db_path,
    const DesiredState& desired_state,
    const std::string& method,
    const std::string& path_suffix,
    const std::string& body,
    const std::vector<std::pair<std::string, std::string>>& headers,
    std::string* error_code,
    std::string* error_message, bool* definitely_not_sent) const {
  if (definitely_not_sent) *definitely_not_sent = true;
  DispatchExecutionTelemetry telemetry(headers, desired_state.plane_name,
      "voice_maker", FindVoiceMakerInstance(desired_state));
  if (!IsEnabled(desired_state)) {
    if (error_code != nullptr) {
      *error_code = "voice_maker_disabled";
    }
    if (error_message != nullptr) {
      *error_message = "voice maker is not enabled for this plane";
    }
    return std::nullopt;
  }
  const auto target = ResolveTarget(desired_state);
  if (!target.has_value()) {
    if (error_code != nullptr) {
      *error_code = "voice_maker_target_missing";
    }
    if (error_message != nullptr) {
      *error_message = "voice maker service target is not available";
    }
    return std::nullopt;
  }

  if (definitely_not_sent) *definitely_not_sent = false;
  try {
    auto result = SendPlaneVoiceRequest(
        db_path,
        desired_state.plane_name,
        *target,
        "voice-maker",
        "voice-maker",
        method,
        NormalizeVoiceMakerPathSuffix(path_suffix),
        body,
        headers);
    telemetry.Report(result.status_code(), !result.local());
    return result;
  } catch (const std::exception& error) {
    if (definitely_not_sent) {
      const auto* transport = dynamic_cast<const ControllerTransportError*>(&error);
      *definitely_not_sent = transport && !transport->MayHaveStarted();
    }
    if (error_code != nullptr) {
      *error_code = "voice_maker_upstream_failed";
    }
    if (error_message != nullptr) {
      *error_message = error.what();
    }
    return std::nullopt;
  }
}

}  // namespace naim::controller
