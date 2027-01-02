#include "naim/api/interaction/interaction_http_executor_factory.h"

#include "naim/control/interaction/active_device_dispatch.h"
#include "naim/control/interaction/durable_dispatch.h"
#include "naim/control/interaction/interaction_completion_policy_support.h"
#include "naim/control/interaction/interaction_continuation_payload_builder.h"
#include "naim/control/interaction/interaction_dispatch_registry.h"
#include "naim/control/interaction/interaction_text_post_processor.h"
#include "naim/control/interaction/interaction_upstream_event_parser.h"
#include "naim/control/interaction/provided_context_policy.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_request_context.h"
#include "naim/http/scoped_interaction_client_cancellation.h"
#include "naim/knowledge/context_budget.h"
#include "naim/runtime/dispatch_reservation_contract.h"
#include "naim/runtime/scheduling_telemetry.h"
#include "naim/state/sqlite_store.h"

#include <algorithm>
#include <cctype>
#include <utility>

using nlohmann::json;

namespace naim::controller {

InteractionHttpExecutorFactory::InteractionHttpExecutorFactory(
    const InteractionHttpSupport &support, InteractionRequestClass request_class,
    int timeout_ms, const HttpRequest* stream_request, bool dispatch_no_wait)
    : support_(support), request_class_(request_class),
      deadline_(std::chrono::steady_clock::now() +
                std::chrono::milliseconds(std::clamp(timeout_ms, 1, 180000))),
      timeout_ms_(std::clamp(timeout_ms, 1, 180000)),
      stream_request_(stream_request), dispatch_no_wait_(dispatch_no_wait) {}

InteractionHttpExecutorFactory::InteractionHttpExecutorFactory(
    const InteractionHttpSupport &support, int timeout_ms,
    std::chrono::steady_clock::time_point job_deadline)
    : InteractionHttpExecutorFactory(support, InteractionRequestClass::Background, timeout_ms) {
  job_deadline_ = job_deadline;
}

std::chrono::steady_clock::time_point
InteractionHttpExecutorFactory::DispatchDeadline() const {
  if (!job_deadline_) return deadline_;
  return std::min(std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms_),
                  *job_deadline_);
}

namespace {
struct BackgroundCost {
  int input_tokens_estimate = 0;
  unsigned size_class = 0;
};

constexpr unsigned BackgroundSizeClass(int tokens) {
  if (tokens < 2048) return 1;
  if (tokens < 4096) return 2;
  if (tokens < 32768) return 3;
  return 4;
}

constexpr bool RequiresBackgroundIsolation(unsigned size_class) {
  return size_class >= 2;
}

static_assert(BackgroundSizeClass(2047) == 1 &&
              !RequiresBackgroundIsolation(BackgroundSizeClass(2047)));
static_assert(BackgroundSizeClass(2048) == 2 &&
              RequiresBackgroundIsolation(BackgroundSizeClass(2048)));
static_assert(BackgroundSizeClass(4095) == 2 && BackgroundSizeClass(4096) == 3);

BackgroundCost EstimateBackgroundCost(const std::string& body) {
  const auto envelope = json::parse(body, nullptr, false);
  if (!envelope.is_object()) return {};
  const auto payload = envelope.find("payload");
  const auto& input = payload != envelope.end() && payload->is_object() ? *payload : envelope;
  const auto tokens = naim::knowledge::EstimateContextTokens(input);
  return {tokens, BackgroundSizeClass(tokens)};
}

std::shared_ptr<InteractionDispatchQueue::Permit>
AcquireDispatch(const PlaneInteractionResolution &resolution,
                InteractionRequestClass request_class,
                std::chrono::steady_clock::time_point deadline,
                const std::string& request_id, bool reserve_replica,
                BackgroundCost background_cost, bool no_wait) {
  const auto queue =
      InteractionDispatchRegistry::Instance().ForPlane(resolution.desired_state);
  auto admission = reserve_replica ? InteractionDispatchRegistry::ReplicaAdmission(
      resolution.desired_state, resolution.db_path, request_id)
      : InteractionDispatchQueue::AdmissionCheck{};
  const bool priority_background = background_cost.size_class != 0 && queue &&
      queue->mode() == InteractionDispatchMode::InteractivePriority;
  if (priority_background && !admission.blocked_devices) {
    admission = ActiveDeviceDispatch::WaitForDevices(
        resolution.db_path, {InteractionDispatchRegistry::ModelDevices(resolution.desired_state)},
        resolution.desired_state.plane_name, request_id);
  }
  admission.background_cost_class = background_cost.size_class;
  admission.background_input_tokens_estimate = background_cost.input_tokens_estimate;
  admission.exclusive = priority_background && RequiresBackgroundIsolation(background_cost.size_class);
  return AcquireDurable(queue, resolution.db_path, resolution.desired_state.plane_name,
                        request_class, deadline,
                        InteractionDispatchQueue::BackgroundPolicy::AllowAging, request_id,
                        admission, no_wait);
}

bool CanReserveModelRequest(
    const PlaneInteractionResolution& resolution, const ControllerEndpointTarget& target,
    const std::string& body) {
  if (!InteractionDispatchRegistry::ReplicaReservationsEnabled() ||
      !resolution.plane_record || target.direct_proxy_token.empty() ||
      !resolution.desired_state.protected_plane ||
      resolution.plane_record->generation != resolution.plane_record->applied_generation)
    return false;
  const auto envelope = json::parse(body, nullptr, false);
  if (!envelope.is_object() || !envelope.contains("desired_state") ||
      !envelope.value("payload", json{}).is_object())
    return false;
  const auto& payload = envelope.at("payload");
  if (!ProvidedContextPolicy{}.IsProvidedOnly(payload) &&
      resolution.desired_state.tool_disclosure && resolution.desired_state.tool_disclosure->enabled)
    return false;
  const auto warmup = json::json_pointer("/response_format/json_schema/name");
  return !payload.contains(warmup) || payload.at(warmup) != "naim_cache_warmup_v1";
}

std::string ReserveModelRequest(
    const PlaneInteractionResolution& resolution,
    const std::shared_ptr<InteractionDispatchQueue::Permit>& permit,
    std::chrono::steady_clock::time_point deadline, std::string* excluded,
    const std::string& request_id) {
  if (std::chrono::steady_clock::now() >= deadline)
    throw InteractionDispatchError("interaction_queue_timeout", 504);
  return InteractionDispatchRegistry::Instance().ReserveReplica(
      permit, resolution.desired_state, resolution.db_path, resolution.plane_record->generation,
      deadline, excluded, request_id);
}

void CheckGeneration(const PlaneInteractionResolution& resolution) {
  if (!resolution.plane_record || resolution.db_path.empty() || resolution.db_path == ":memory:")
    return;
  InteractionDispatchRegistry::RequireCurrentGeneration(ControllerStore(resolution.db_path),
      resolution.desired_state.plane_name, resolution.plane_record->generation);
}

struct ModelDispatch {
  std::shared_ptr<InteractionDispatchQueue::Permit> permit;
  std::string reservation;
  std::string excluded;
};

ModelDispatch PrepareModelDispatch(
    const PlaneInteractionResolution& resolution, const ControllerEndpointTarget& target,
    const std::string& body, InteractionRequestClass request_class,
    std::chrono::steady_clock::time_point deadline, const std::string& request_id,
    bool no_wait) {
  const bool reserve_replica = CanReserveModelRequest(resolution, target, body);
  const auto cost = request_class == InteractionRequestClass::Background
      ? EstimateBackgroundCost(body) : BackgroundCost{};
  for (;;) {
    ModelDispatch dispatch;
    dispatch.permit = AcquireDispatch(resolution, request_class, deadline, request_id,
                                       reserve_replica, cost, no_wait);
    if (dispatch.permit) CheckGeneration(resolution);
    if (!reserve_replica || !dispatch.permit) return dispatch;
    try {
      dispatch.reservation = ReserveModelRequest(
          resolution, dispatch.permit, deadline, &dispatch.excluded, request_id);
      return dispatch;
    } catch (const InteractionDispatchError& error) {
      if (error.code != "dispatch_replica_became_unavailable") throw;
      if (no_wait) throw InteractionDispatchError("interaction_background_deferred", 429);
      // The ledger changed after the grant. Return the permit and wait in the
      // queue again. No request has been sent to Interaction or Infer yet.
      LogSchedulingEvent({{"event", "admission"}, {"outcome", "waiting"},
                          {"reason", error.code}, {"request_id", request_id},
                          {"plane", resolution.desired_state.plane_name}});
    }
  }
}

json DispatchErrorPayload(const InteractionDispatchError &error) {
  return {{"error",
           {{"code", error.code},
            {"message", "Model dispatch did not start"},
            {"retryable", error.code == "interaction_background_deferred"}}}};
}
} // namespace

HttpResponse InteractionHttpExecutorFactory::SendWithDispatch(
    const PlaneInteractionResolution &resolution,
    const ControllerEndpointTarget &target, const std::string &method,
    const std::string &path, const std::string &body,
    const std::string &request_id,
    const std::vector<std::pair<std::string, std::string>> &headers) const {
  try {
    const auto deadline = DispatchDeadline();
    const auto scheduling_id = naim::SchedulingRequestId(request_id);
    const bool model_work = method == "POST" && path == "/v1/chat/completions";
    const auto [permit, reservation, excluded] = model_work
        ? PrepareModelDispatch(resolution, target, body, request_class_, deadline, scheduling_id,
                               std::exchange(dispatch_no_wait_, false))
        : ModelDispatch{};
    auto trusted_headers = headers;
    std::erase_if(trusted_headers, [](const auto& header) {
      auto name = header.first;
      std::transform(name.begin(), name.end(), name.begin(),
                     [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
      return name == naim::kDispatchReservationHeader || name == naim::kDispatchProofHeader ||
             name == naim::kDispatchExcludedHeader || name == "x-naim-request-id";
    });
    trusted_headers.emplace_back(naim::kSchedulingRequestHeader, scheduling_id);
    if (!reservation.empty()) {
      trusted_headers.emplace_back(naim::kDispatchReservationHeader, reservation);
      if (!excluded.empty())
        trusted_headers.emplace_back(naim::kDispatchExcludedHeader, excluded);
    }
    ActiveDeviceDispatch active(resolution.db_path, resolution.desired_state.plane_name,
        resolution.plane_record ? resolution.plane_record->generation : 0,
        "interaction", permit, reservation, model_work && !permit
            ? InteractionDispatchRegistry::ModelDevices(resolution.desired_state)
            : std::vector<std::string>{});
    active.Start();
    bool answered = false;
    HttpResponse response;
    try {
      response = support_.SendRuntimeHttpRequest(
          resolution, target, method, path, body, scheduling_id, trusted_headers, &answered);
    } catch (const ControllerTransportError& error) {
      if (!error.MayHaveStarted()) active.Complete();
      throw;
    }
    if (answered && response.status_code >= 200 && response.status_code < 500) active.Complete();
    response.headers["x-naim-dispatch-queue-wait-ms"] =
        std::to_string(permit ? permit->wait_ms() : 0);
    return response;
  } catch (const InteractionDispatchError &error) {
    return support_.BuildJsonResponse(error.status, DispatchErrorPayload(error),
                                      {});
  }
}

InteractionStreamingUpstreamConnection
InteractionHttpExecutorFactory::OpenWithDispatch(
    const PlaneInteractionResolution &resolution,
    const ControllerEndpointTarget &target, const std::string &request_id,
    const std::string &body) const {
  std::shared_ptr<InteractionDispatchQueue::Permit> permit;
  std::shared_ptr<ActiveDeviceDispatch> active;
  std::string excluded;
  std::string reservation;
  const auto deadline = DispatchDeadline();
  const auto scheduling_id = naim::SchedulingRequestId(request_id);
  try {
    // The durable queue needs the original request. Keep this scope out of
    // JSON response construction to preserve the interaction stream contract.
    std::optional<ControllerRequestContext::Scope> dispatch_context;
    if (stream_request_) dispatch_context.emplace(*stream_request_);
    auto dispatch = PrepareModelDispatch(resolution, target, body, request_class_, deadline,
                                         scheduling_id, std::exchange(dispatch_no_wait_, false));
    permit = std::move(dispatch.permit);
    reservation = std::move(dispatch.reservation);
    excluded = std::move(dispatch.excluded);
    active = std::make_shared<ActiveDeviceDispatch>(resolution.db_path,
        resolution.desired_state.plane_name,
        resolution.plane_record ? resolution.plane_record->generation : 0,
        "interaction", permit, reservation, !permit
            ? InteractionDispatchRegistry::ModelDevices(resolution.desired_state)
            : std::vector<std::string>{});
    active->Start();
  } catch (const InteractionDispatchError &error) {
    throw InteractionUpstreamHttpError(error.status,
                                       DispatchErrorPayload(error).dump());
  }
  InteractionStreamingUpstreamConnection stream;
  try {
    stream = support_.OpenRuntimeStream(resolution, target, scheduling_id, body, reservation, excluded);
  } catch (const ControllerTransportError& error) {
    if (!error.MayHaveStarted()) active->Complete();
    throw;
  } catch (const InteractionUpstreamHttpError& error) {
    if (error.status_code() >= 400 && error.status_code() < 500) active->Complete();
    throw;
  }
  stream.headers["x-naim-dispatch-queue-wait-ms"] =
      std::to_string(permit ? permit->wait_ms() : 0);
  if (active) {
    auto close = std::move(stream.close);
    stream.close = [close = std::move(close), active]() mutable {
      if (close) close();
      active.reset();
    };
    stream.complete = [active = std::move(active)] { active->Complete(); };
  }
  return stream;
}

InteractionPlaneResolver InteractionHttpExecutorFactory::MakePlaneResolver() const {
  return InteractionPlaneResolver(
      support_.settings().node_names,
      support_.settings().direct_runtime,
      [&](const naim::DesiredState& desired_state) {
        return support_.FindInferInstanceName(desired_state);
      },
      [&](const naim::HostObservation& observation) {
        return support_.ParseInstanceRuntimeStatuses(observation);
      },
      [&](const naim::HostObservation& observation,
          const std::string& plane_name) {
        return support_.ObservationMatchesPlane(observation, plane_name);
      },
      [&](const naim::DesiredState& desired_state,
          const naim::HostObservation& observation) {
        return support_.BuildPlaneScopedRuntimeStatus(desired_state, observation);
      },
      [&](const std::string& gateway_listen, int fallback_port) {
        return support_.ParseInteractionTarget(gateway_listen, fallback_port);
      },
      [&](const naim::DesiredState& desired_state) {
        return support_.ResolvePlaneLocalInteractionTarget(desired_state);
      },
      [&](naim::ControllerStore& store,
          const naim::DesiredState& desired_state) {
        return support_.CountReadyWorkerMembers(store, desired_state);
      },
      [&](const std::optional<ControllerEndpointTarget>& target,
          const std::string& path) {
        return support_.ProbeControllerTargetOk(target, path);
      },
      [&](const naim::DesiredState& desired_state,
          const std::string& node_name) {
        return support_.DescribeUnsupportedControllerLocalRuntime(
            desired_state, node_name);
      },
      support_.telemetry());
}

InteractionSessionExecutor InteractionHttpExecutorFactory::MakeSessionExecutor() const {
  return InteractionSessionExecutor(
      [&](const PlaneInteractionResolution &resolution, json payload,
          bool force_stream, const ResolvedInteractionPolicy &resolved_policy,
          bool structured_output_json) {
        return support_.BuildInteractionRuntimeRequestBody(
            resolution,
            std::move(payload),
            force_stream,
            resolved_policy,
            structured_output_json);
      },
      [&](const PlaneInteractionResolution &resolution,
          const ControllerEndpointTarget &target, const std::string &request_id,
          const std::string &body) {
        const HttpResponse response =
            SendWithDispatch(resolution, target, "POST", "/v1/chat/completions",
                             body, request_id,
                             {{"Accept", "application/json"},
                              {"X-Naim-Request-Id", request_id}});
        return InteractionUpstreamResponse{
            response.status_code,
            response.body,
            response.headers,
        };
      },
      [](const json &payload) {
        return InteractionUpstreamEventParser{}.ExtractInteractionUsage(payload);
      },
      [](const json &payload) {
        return InteractionTextPostProcessor{}.ExtractInteractionText(payload);
      },
      [](const json &payload) {
        return InteractionUpstreamEventParser{}.ExtractInteractionFinishReason(
            payload);
      },
      [](const std::string &input, const std::string &marker,
         bool *marker_seen) {
        return InteractionTextPostProcessor{}.RemoveCompletionMarkers(
            input, marker, marker_seen);
      },
      [](const InteractionCompletionPolicy &policy,
         int total_completion_tokens) {
        return InteractionCompletionPolicySupport{}.SessionReachedTargetLength(
            policy, total_completion_tokens);
      },
      [](const InteractionCompletionPolicy &policy,
         const InteractionSegmentSummary &summary) {
        return InteractionCompletionPolicySupport{}.CanCompleteOnNaturalStop(
            policy, summary);
      },
      [](const json &original_payload, const std::string &accumulated_text,
         const InteractionCompletionPolicy &policy,
         bool natural_stop_without_marker, int total_completion_tokens) {
        return InteractionContinuationPayloadBuilder{}.Build(
            original_payload,
            accumulated_text,
            policy,
            natural_stop_without_marker,
            total_completion_tokens);
      });
}

InteractionStreamSegmentExecutor
InteractionHttpExecutorFactory::MakeStreamSegmentExecutor() const {
  return InteractionStreamSegmentExecutor(
      [&](const PlaneInteractionResolution &resolution, json payload,
          bool force_stream, const ResolvedInteractionPolicy &resolved_policy,
          bool structured_output_json) {
        return support_.BuildInteractionRuntimeRequestBody(
            resolution,
            std::move(payload),
            force_stream,
            resolved_policy,
            structured_output_json);
      },
      [&](const PlaneInteractionResolution &resolution,
          const ControllerEndpointTarget &target, const std::string &request_id,
          const std::string &body) {
        return OpenWithDispatch(resolution, target, request_id, body);
      },
      [&](const PlaneInteractionResolution &resolution,
          const ControllerEndpointTarget &target, const std::string &request_id,
          const std::string &body) {
        const HttpResponse response =
            SendWithDispatch(resolution, target, "POST", "/v1/chat/completions",
                             body, request_id,
                             {{"Accept", "application/json"},
                              {"X-Naim-Request-Id", request_id}});
        return InteractionUpstreamResponse{
            response.status_code,
            response.body,
            response.headers,
        };
      },
      [](std::string text) {
        return InteractionTextPostProcessor{}.SanitizeInteractionText(
            std::move(text));
      },
      [](const json &payload) {
        return InteractionUpstreamEventParser{}.ExtractInteractionUsage(payload);
      },
      [](const json &payload) {
        return InteractionTextPostProcessor{}.ExtractInteractionText(payload);
      },
      [](const json &payload) {
        return InteractionUpstreamEventParser{}.ExtractInteractionFinishReason(
            payload);
      });
}

InteractionProxyExecutor InteractionHttpExecutorFactory::MakeProxyExecutor(
    ResolveRequestContextFn resolve_request_context) const {
  return InteractionProxyExecutor(
      [&](const PlaneInteractionResolution &resolution, json payload,
          bool force_stream, const ResolvedInteractionPolicy &resolved_policy,
          bool structured_output_json) {
        return support_.BuildInteractionRuntimeRequestBody(
            resolution,
            std::move(payload),
            force_stream,
            resolved_policy,
            structured_output_json);
      },
      [&](const PlaneInteractionResolution &resolution,
          const ControllerEndpointTarget &target, const std::string &method,
          const std::string &path, const std::string &body,
          const std::string &request_id) {
        const HttpResponse response =
            SendWithDispatch(resolution, target, method, path, body, request_id,
                             {{"Accept", "application/json"},
                              {"X-Naim-Request-Id", request_id}});
        return InteractionUpstreamResponse{
            response.status_code,
            response.body,
            response.headers,
        };
      },
      std::move(resolve_request_context));
}

InteractionStreamRequestResolver
InteractionHttpExecutorFactory::MakeStreamRequestResolver() const {
  return InteractionStreamRequestResolver(
      [&](const std::string& db_path, const std::string& plane_name) {
        return MakePlaneResolver().Resolve(db_path, plane_name);
      },
      [](const PlaneInteractionResolution&, InteractionRequestContext*) {
        return std::optional<InteractionValidationError>{};
      });
}

InteractionStreamHttpRequestPreparationService
InteractionHttpExecutorFactory::MakeStreamRequestPreparationService(
    ResolveRequestContextFn resolve_request_context) const {
  return InteractionStreamHttpRequestPreparationService(
      MakeStreamRequestResolver(),
      std::move(resolve_request_context));
}

InteractionStreamSessionExecutor
InteractionHttpExecutorFactory::MakeStreamSessionExecutor() const {
  return InteractionStreamSessionExecutor(
      [](const InteractionCompletionPolicy& policy,
         int total_completion_tokens) {
        return InteractionCompletionPolicySupport{}.SessionReachedTargetLength(
            policy, total_completion_tokens);
      },
      [](const InteractionCompletionPolicy& policy,
         const InteractionSegmentSummary& summary) {
        return InteractionCompletionPolicySupport{}.CanCompleteOnNaturalStop(
            policy, summary);
      },
      [](const json& original_payload,
         const std::string& accumulated_text,
         const InteractionCompletionPolicy& policy,
         bool natural_stop_without_marker,
         int total_completion_tokens) {
        return InteractionContinuationPayloadBuilder{}.Build(
            original_payload,
            accumulated_text,
            policy,
            natural_stop_without_marker,
            total_completion_tokens);
      });
}

}  // namespace naim::controller
