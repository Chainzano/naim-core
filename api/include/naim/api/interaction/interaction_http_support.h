#pragma once

#include <map>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/host/runtime_proxy_request.h"
#include "naim/control/infra/controller_language_support.h"
#include "naim/control/infra/controller_runtime_support_service.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/interaction/interaction_runtime_support_service.h"
#include "naim/control/interaction/interaction_types.h"
#include "naim/control/observation/plane_observation_matcher.h"
#include "naim/control/plane/desired_state_policy_service.h"
#include "naim/control/settings/control_settings.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"
#include "naim/http/controller_network_manager.h"

#include "naim/core/platform_compat.h"
#include "naim/runtime/runtime_status.h"
#include "naim/state/models.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

class TelemetryLiveStore;

class InteractionHttpSupport final {
 public:
  InteractionHttpSupport(
      const naim::controller::ControllerRuntimeSupportService& runtime_support_service,
      const naim::controller::DesiredStatePolicyService& desired_state_policy_service,
      const naim::controller::InteractionRuntimeSupportService& interaction_runtime_support_service,
      const ControlSettings& settings,
      const TelemetryLiveStore* telemetry = nullptr);

  const ControlSettings& settings() const { return settings_; }
  const TelemetryLiveStore* telemetry() const { return telemetry_; }

  HttpResponse BuildJsonResponse(
      int status_code,
      const nlohmann::json& payload,
      const std::map<std::string, std::string>& headers) const;
  std::string BuildInteractionUpstreamBody(
      const naim::controller::PlaneInteractionResolution& resolution,
      nlohmann::json payload,
      bool force_stream,
      const naim::controller::ResolvedInteractionPolicy& resolved_policy,
      bool structured_output_json) const;
  std::string BuildInteractionRuntimeRequestBody(
      const naim::controller::PlaneInteractionResolution& resolution,
      nlohmann::json payload,
      bool force_stream,
      const naim::controller::ResolvedInteractionPolicy& resolved_policy,
      bool structured_output_json) const;
  std::optional<std::string> FindInferInstanceName(const naim::DesiredState& desired_state) const;
  std::vector<naim::RuntimeProcessStatus> ParseInstanceRuntimeStatuses(
      const naim::HostObservation& observation) const;
  bool ObservationMatchesPlane(
      const naim::HostObservation& observation,
      const std::string& plane_name) const;
  std::optional<naim::RuntimeStatus> BuildPlaneScopedRuntimeStatus(
      const naim::DesiredState& desired_state,
      const naim::HostObservation& observation) const;
  std::optional<naim::controller::ControllerEndpointTarget> ParseInteractionTarget(
      const std::string& gateway_listen,
      int fallback_port) const;
  std::optional<naim::controller::ControllerEndpointTarget> ResolvePlaneLocalInteractionTarget(
      const naim::DesiredState& desired_state) const;
  int CountReadyWorkerMembers(
      naim::ControllerStore& store,
      const naim::DesiredState& desired_state) const;
  bool ProbeControllerTargetOk(
      const std::optional<naim::controller::ControllerEndpointTarget>& target,
      const std::string& path) const;
  std::optional<std::string> DescribeUnsupportedControllerLocalRuntime(
      const naim::DesiredState& desired_state,
      const std::string& node_name) const;
  HttpResponse SendControllerHttpRequest(
      const naim::controller::ControllerEndpointTarget& target,
      const std::string& method,
      const std::string& path,
      const std::string& body,
      const std::vector<std::pair<std::string, std::string>>& headers) const;
  HttpResponse SendRuntimeHttpRequest(
      const naim::controller::PlaneInteractionResolution& resolution,
      const naim::controller::ControllerEndpointTarget& target,
      const std::string& method,
      const std::string& path,
      const std::string& body,
      const std::string& request_id,
      const std::vector<std::pair<std::string, std::string>>& headers,
      bool* answered = nullptr) const;
  naim::controller::InteractionStreamingUpstreamConnection OpenRuntimeStream(
      const naim::controller::PlaneInteractionResolution& resolution,
      const naim::controller::ControllerEndpointTarget& target,
      const std::string& request_id, const std::string& body,
      const std::string& dispatch_reservation = {},
      const std::string& dispatch_excluded = {}) const;
  void SendHttpResponse(
      naim::platform::SocketHandle client_fd,
      const HttpResponse& response) const;
  void ShutdownAndCloseSocket(naim::platform::SocketHandle client_fd) const;
  bool SendSseHeaders(
      naim::platform::SocketHandle client_fd,
      const std::map<std::string, std::string>& headers) const;
  bool SendAll(naim::platform::SocketHandle fd, const std::string& payload) const;

 private:
  static naim::controller::RuntimeProxyRequest HostdRuntimeRequest(
      const naim::controller::PlaneInteractionResolution& resolution,
      const naim::controller::ControllerEndpointTarget& target,
      const std::string& method,
      const std::string& path,
      const std::string& body,
      const std::string& request_id,
      const std::vector<std::pair<std::string, std::string>>& headers);
  HttpResponse SendHostdRuntimeProxyRequest(
      const naim::controller::PlaneInteractionResolution& resolution,
      const naim::controller::RuntimeProxyRequest& request,
      bool* answered) const;

  const naim::controller::ControllerRuntimeSupportService& runtime_support_service_;
  const naim::controller::DesiredStatePolicyService& desired_state_policy_service_;
  const naim::controller::InteractionRuntimeSupportService&
      interaction_runtime_support_service_;
  const ControlSettings& settings_;
  const TelemetryLiveStore* telemetry_;
  naim::controller::PlaneObservationMatcher plane_observation_matcher_;
};

}  // namespace naim::controller
