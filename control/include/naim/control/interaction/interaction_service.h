#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "naim/control/interaction/interaction_types.h"
#include "naim/control/settings/controller_node_names.h"
#include "naim/control/settings/direct_runtime_routes.h"

namespace naim::controller {

// The bounds of naim_ctx.executor.maxPackageBytes (the whole chain).
inline constexpr std::int64_t kMinExecutorPackageBytes = 1024 * 1024;
inline constexpr std::int64_t kMaxExecutorPackageBytes = 64 * 1024 * 1024;

// The client capabilities of the request field naim_ctx.capabilities.
bool IsNaimCtxCapability(std::string_view capability);

// Reads the request field naim_ctx: {"capabilities": [...], "executor":
// {"runtime", "libs", "sandbox", "maxPackageBytes"}}. Both keys are optional
// and exact. Returns the invalid field and a message, or nullopt.
std::optional<std::pair<std::string, std::string>> ParseNaimCtx(
    const nlohmann::json& value, std::vector<std::string>* capabilities,
    std::optional<NaimCtxExecutor>* executor);

class InteractionRequestValidator {
 public:
  nlohmann::json ParsePayload(const std::string& body) const;

  std::optional<InteractionValidationError> ValidateAndNormalizeRequest(
      const PlaneInteractionResolution& resolution,
      const nlohmann::json& original_payload,
      InteractionRequestContext* context) const;

 private:
  std::optional<InteractionValidationError> ValidateToolFields(
      const nlohmann::json& payload) const;

  std::optional<InteractionValidationError> ValidateToolMessages(
      const nlohmann::json& messages) const;
};

class InteractionContractResponder {
 public:
  nlohmann::json BuildStandaloneErrorPayload(
      const std::string& request_id,
      const std::string& code,
      const std::string& message,
      bool retryable,
      const std::optional<std::string>& plane_name = std::nullopt,
      const std::optional<std::string>& reason = std::nullopt,
      const std::optional<std::string>& served_model_name = std::nullopt,
      const std::optional<std::string>& active_model_id = std::nullopt,
      const nlohmann::json& details = nlohmann::json::object()) const;

  nlohmann::json BuildPlaneErrorPayload(
      const PlaneInteractionResolution& resolution,
      const std::string& request_id,
      const std::string& code,
      const std::string& message,
      bool retryable,
      const nlohmann::json& details = nlohmann::json::object()) const;
};

class InteractionSessionPresenter {
 public:
  nlohmann::json BuildSessionPayload(const InteractionSessionResult& result) const;

  std::optional<nlohmann::json> ParseStructuredOutputObject(
      const std::string& text) const;

  InteractionJsonResponseSpec BuildResponseSpec(
      const PlaneInteractionResolution& resolution,
      const InteractionRequestContext& request_context,
      const InteractionSessionResult& result) const;
};

class InteractionStreamPresenter {
 public:
  nlohmann::json BuildSessionStartedEvent(
      const std::string& request_id,
      const std::string& session_id,
      const std::string& plane_name,
      const PlaneInteractionResolution& resolution,
      const InteractionRequestContext& request_context) const;

  nlohmann::json BuildSegmentStartedEvent(
      const std::string& request_id,
      const std::string& session_id,
      int segment_index) const;

  nlohmann::json BuildSegmentCompleteEvent(
      const std::string& request_id,
      const std::string& session_id,
      int segment_index,
      const InteractionSegmentSummary& summary) const;

  nlohmann::json BuildContinuationStartedEvent(
      const std::string& request_id,
      const std::string& session_id,
      int continuation_index,
      const InteractionSegmentSummary& summary) const;

  nlohmann::json BuildSessionFailedEvent(
      const std::string& request_id,
      const std::string& session_id,
      const std::string& code,
      const std::string& message,
      bool retryable,
      const InteractionSessionResult& session,
      const std::optional<nlohmann::json>& session_payload = std::nullopt,
      const nlohmann::json& details = nlohmann::json::object()) const;

  nlohmann::json BuildErrorEvent(
      const std::string& request_id,
      const std::string& code,
      const std::string& message,
      bool retryable,
      const std::string& plane_name,
      const nlohmann::json& details = nlohmann::json::object()) const;

  nlohmann::json BuildSessionCompleteEvent(
      const PlaneInteractionResolution& resolution,
      const std::string& request_id,
      const InteractionSessionResult& session,
      const nlohmann::json& session_payload,
      const InteractionRequestContext& request_context) const;

  nlohmann::json BuildCompleteEvent(
      const PlaneInteractionResolution& resolution,
      const std::string& request_id,
      const InteractionRequestContext& request_context,
      const InteractionSessionResult& session,
      const nlohmann::json& session_payload,
      const std::optional<nlohmann::json>& parsed_structured_output) const;
};

class InteractionSessionExecutor {
 public:
  using BuildInteractionUpstreamBodyFn = std::function<std::string(
      const PlaneInteractionResolution&,
      nlohmann::json,
      bool,
      const ResolvedInteractionPolicy&,
      bool)>;
  using SendInteractionRequestFn = std::function<InteractionUpstreamResponse(
      const PlaneInteractionResolution&,
      const ControllerEndpointTarget&,
      const std::string&,
      const std::string&)>;
  using ExtractInteractionUsageFn =
      std::function<nlohmann::json(const nlohmann::json&)>;
  using ExtractInteractionTextFn =
      std::function<std::string(const nlohmann::json&)>;
  using ExtractInteractionFinishReasonFn =
      std::function<std::string(const nlohmann::json&)>;
  using RemoveCompletionMarkersFn = std::function<std::string(
      const std::string&,
      const std::string&,
      bool*)>;
  using SessionReachedTargetLengthFn =
      std::function<bool(const InteractionCompletionPolicy&, int)>;
  using CanCompleteOnNaturalStopFn = std::function<bool(
      const InteractionCompletionPolicy&,
      const InteractionSegmentSummary&)>;
  using BuildContinuationPayloadFn = std::function<nlohmann::json(
      const nlohmann::json&,
      const std::string&,
      const InteractionCompletionPolicy&,
      bool,
      int)>;

  InteractionSessionExecutor(
      BuildInteractionUpstreamBodyFn build_interaction_upstream_body,
      SendInteractionRequestFn send_interaction_request,
      ExtractInteractionUsageFn extract_interaction_usage,
      ExtractInteractionTextFn extract_interaction_text,
      ExtractInteractionFinishReasonFn extract_interaction_finish_reason,
      RemoveCompletionMarkersFn remove_completion_markers,
      SessionReachedTargetLengthFn session_reached_target_length,
      CanCompleteOnNaturalStopFn can_complete_on_natural_stop,
      BuildContinuationPayloadFn build_continuation_payload);

  InteractionSessionResult Execute(
      const PlaneInteractionResolution& resolution,
      const InteractionRequestContext& request_context) const;

 private:
  BuildInteractionUpstreamBodyFn build_interaction_upstream_body_;
  SendInteractionRequestFn send_interaction_request_;
  ExtractInteractionUsageFn extract_interaction_usage_;
  ExtractInteractionTextFn extract_interaction_text_;
  ExtractInteractionFinishReasonFn extract_interaction_finish_reason_;
  RemoveCompletionMarkersFn remove_completion_markers_;
  SessionReachedTargetLengthFn session_reached_target_length_;
  CanCompleteOnNaturalStopFn can_complete_on_natural_stop_;
  BuildContinuationPayloadFn build_continuation_payload_;
};

class InteractionProxyExecutor {
 public:
  using BuildInteractionUpstreamBodyFn = std::function<std::string(
      const PlaneInteractionResolution&,
      nlohmann::json,
      bool,
      const ResolvedInteractionPolicy&,
      bool)>;
  using SendProxyRequestFn = std::function<InteractionUpstreamResponse(
      const PlaneInteractionResolution&,
      const ControllerEndpointTarget&,
      const std::string&,
      const std::string&,
      const std::string&,
      const std::string&)>;
  using ResolveRequestSkillsFn = std::function<std::optional<InteractionValidationError>(
      const PlaneInteractionResolution&,
      InteractionRequestContext*)>;

  InteractionProxyExecutor(
      BuildInteractionUpstreamBodyFn build_interaction_upstream_body,
      SendProxyRequestFn send_proxy_request,
      ResolveRequestSkillsFn resolve_request_skills);

  InteractionProxyResult Execute(
      const PlaneInteractionResolution& resolution,
      const std::string& request_id,
      const std::string& method,
      const std::string& path,
      const std::string& body) const;

 private:
  BuildInteractionUpstreamBodyFn build_interaction_upstream_body_;
  SendProxyRequestFn send_proxy_request_;
  ResolveRequestSkillsFn resolve_request_skills_;
};

class InteractionStreamRequestResolver {
 public:
  using ResolvePlaneInteractionFn = std::function<PlaneInteractionResolution(
      const std::string&,
      const std::string&)>;
  using ResolveRequestSkillsFn = std::function<std::optional<InteractionValidationError>(
      const PlaneInteractionResolution&,
      InteractionRequestContext*)>;

  InteractionStreamRequestResolver(
      ResolvePlaneInteractionFn resolve_plane_interaction,
      ResolveRequestSkillsFn resolve_request_skills);

  InteractionStreamResolutionResult Resolve(
      const std::string& db_path,
      const std::string& plane_name,
      const std::string& request_body,
      const std::string& request_id) const;

 private:
  ResolvePlaneInteractionFn resolve_plane_interaction_;
  ResolveRequestSkillsFn resolve_request_skills_;
};

class InteractionStreamSessionExecutor {
 public:
  using SessionReachedTargetLengthFn =
      std::function<bool(const InteractionCompletionPolicy&, int)>;
  using CanCompleteOnNaturalStopFn = std::function<bool(
      const InteractionCompletionPolicy&,
      const InteractionSegmentSummary&)>;
  using BuildContinuationPayloadFn = std::function<nlohmann::json(
      const nlohmann::json&,
      const std::string&,
      const InteractionCompletionPolicy&,
      bool,
      int)>;
  using ExecuteStreamedSegmentFn = std::function<StreamedInteractionSegmentResult(
      const nlohmann::json&,
      int)>;
  using SendEventFn =
      std::function<bool(const std::string&, const nlohmann::json&)>;
  using SendDoneFn = std::function<bool()>;

  InteractionStreamSessionExecutor(
      SessionReachedTargetLengthFn session_reached_target_length,
      CanCompleteOnNaturalStopFn can_complete_on_natural_stop,
      BuildContinuationPayloadFn build_continuation_payload);

  InteractionSessionResult Execute(
      const std::string& request_id,
      const std::string& session_id,
      const std::string& plane_name,
      const PlaneInteractionResolution& resolution,
      const InteractionRequestContext& request_context,
      const ResolvedInteractionPolicy& resolved_policy,
      ExecuteStreamedSegmentFn execute_streamed_segment,
      SendEventFn send_event,
      SendDoneFn send_done) const;

 private:
  SessionReachedTargetLengthFn session_reached_target_length_;
  CanCompleteOnNaturalStopFn can_complete_on_natural_stop_;
  BuildContinuationPayloadFn build_continuation_payload_;
};

class InteractionStreamSegmentExecutor {
 public:
  using BuildInteractionUpstreamBodyFn = std::function<std::string(
      const PlaneInteractionResolution&,
      nlohmann::json,
      bool,
      const ResolvedInteractionPolicy&,
      bool)>;
  using OpenStreamingRequestFn =
      std::function<InteractionStreamingUpstreamConnection(
          const PlaneInteractionResolution&, const ControllerEndpointTarget&,
          const std::string&, const std::string&)>;
  using SendFallbackRequestFn = std::function<InteractionUpstreamResponse(
      const PlaneInteractionResolution&,
      const ControllerEndpointTarget&,
      const std::string&,
      const std::string&)>;
  using SanitizeInteractionTextFn =
      std::function<std::string(std::string)>;
  using ExtractInteractionUsageFn =
      std::function<nlohmann::json(const nlohmann::json&)>;
  using ExtractInteractionTextFn =
      std::function<std::string(const nlohmann::json&)>;
  using ExtractInteractionFinishReasonFn =
      std::function<std::string(const nlohmann::json&)>;
  using SendDeltaFn =
      std::function<bool(const std::string&, const std::string&)>;
  using SendEventFn =
      std::function<bool(const std::string&, const nlohmann::json&)>;

  InteractionStreamSegmentExecutor(
      BuildInteractionUpstreamBodyFn build_interaction_upstream_body,
      OpenStreamingRequestFn open_streaming_request,
      SendFallbackRequestFn send_fallback_request,
      SanitizeInteractionTextFn sanitize_interaction_text,
      ExtractInteractionUsageFn extract_interaction_usage,
      ExtractInteractionTextFn extract_interaction_text,
      ExtractInteractionFinishReasonFn extract_interaction_finish_reason);

  StreamedInteractionSegmentResult
  Execute(const PlaneInteractionResolution &resolution,
          const InteractionRequestContext &request_context,
          const ResolvedInteractionPolicy &resolved_policy,
          const std::string &session_id, const std::string &request_id,
          const nlohmann::json &payload, int segment_index,
          SendDeltaFn send_delta, SendEventFn send_event,
          std::function<bool()> context_acknowledged = {}) const;

private:
  // One model request. With raise_after_reasoning_deltas above 0 it reports
  // a reasoning raise when the reasoning reaches that number of deltas.
  StreamedInteractionSegmentResult
  ExecuteAttempt(const PlaneInteractionResolution &resolution,
                 const InteractionRequestContext &request_context,
                 const ResolvedInteractionPolicy &resolved_policy,
                 const std::string &session_id, const std::string &request_id,
                 const nlohmann::json &payload, int segment_index,
                 SendDeltaFn send_delta, SendEventFn send_event,
                 std::function<bool()> context_acknowledged,
                 int raise_after_reasoning_deltas) const;

  BuildInteractionUpstreamBodyFn build_interaction_upstream_body_;
  OpenStreamingRequestFn open_streaming_request_;
  SendFallbackRequestFn send_fallback_request_;
  SanitizeInteractionTextFn sanitize_interaction_text_;
  ExtractInteractionUsageFn extract_interaction_usage_;
  ExtractInteractionTextFn extract_interaction_text_;
  ExtractInteractionFinishReasonFn extract_interaction_finish_reason_;
};

class TelemetryLiveStore;

class InteractionPlaneResolver {
 public:
  using FindInferInstanceNameFn =
      std::function<std::optional<std::string>(const naim::DesiredState&)>;
  using ParseInstanceRuntimeStatusesFn = std::function<
      std::vector<naim::RuntimeProcessStatus>(const naim::HostObservation&)>;
  using ObservationMatchesPlaneFn =
      std::function<bool(const naim::HostObservation&, const std::string&)>;
  using BuildPlaneScopedRuntimeStatusFn = std::function<
      std::optional<naim::RuntimeStatus>(
          const naim::DesiredState&, const naim::HostObservation&)>;
  using ParseInteractionTargetFn =
      std::function<std::optional<ControllerEndpointTarget>(const std::string&, int)>;
  using ResolvePlaneLocalInteractionTargetFn =
      std::function<std::optional<ControllerEndpointTarget>(const naim::DesiredState&)>;
  using CountReadyWorkerMembersFn =
      std::function<int(naim::ControllerStore&, const naim::DesiredState&)>;
  using ProbeControllerTargetOkFn =
      std::function<bool(const std::optional<ControllerEndpointTarget>&, const std::string&)>;
  using DescribeUnsupportedControllerLocalRuntimeFn = std::function<
      std::optional<std::string>(const naim::DesiredState&, const std::string&)>;

  InteractionPlaneResolver(
      const ControllerNodeNames& nodes,
      const DirectRuntimeRoutes& direct_runtime,
      FindInferInstanceNameFn find_infer_instance_name,
      ParseInstanceRuntimeStatusesFn parse_instance_runtime_statuses,
      ObservationMatchesPlaneFn observation_matches_plane,
      BuildPlaneScopedRuntimeStatusFn build_plane_scoped_runtime_status,
      ParseInteractionTargetFn parse_interaction_target,
      ResolvePlaneLocalInteractionTargetFn resolve_plane_local_interaction_target,
      CountReadyWorkerMembersFn count_ready_worker_members,
      ProbeControllerTargetOkFn probe_controller_target_ok,
      DescribeUnsupportedControllerLocalRuntimeFn
          describe_unsupported_controller_local_runtime,
      const TelemetryLiveStore* telemetry = nullptr);

  PlaneInteractionResolution Resolve(
      const std::string& db_path,
      const std::string& plane_name) const;

 private:
  // The primary node observation with the instance statuses that the other
  // nodes of the plane report for their own plane instances.
  naim::HostObservation ObservationWithPlaneInstances(
      naim::ControllerStore& store,
      const naim::DesiredState& desired_state,
      const naim::HostObservation& primary_observation) const;

  const ControllerNodeNames& nodes_;
  const DirectRuntimeRoutes& direct_runtime_;
  FindInferInstanceNameFn find_infer_instance_name_;
  ParseInstanceRuntimeStatusesFn parse_instance_runtime_statuses_;
  ObservationMatchesPlaneFn observation_matches_plane_;
  BuildPlaneScopedRuntimeStatusFn build_plane_scoped_runtime_status_;
  ParseInteractionTargetFn parse_interaction_target_;
  ResolvePlaneLocalInteractionTargetFn resolve_plane_local_interaction_target_;
  CountReadyWorkerMembersFn count_ready_worker_members_;
  ProbeControllerTargetOkFn probe_controller_target_ok_;
  DescribeUnsupportedControllerLocalRuntimeFn
      describe_unsupported_controller_local_runtime_;
  const TelemetryLiveStore* telemetry_;
};

}  // namespace naim::controller
