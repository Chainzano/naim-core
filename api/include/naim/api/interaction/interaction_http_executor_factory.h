#pragma once

#include <chrono>
#include <functional>
#include <optional>

#include "naim/api/interaction/interaction_http_support.h"
#include "naim/api/interaction/interaction_stream_http_request_preparation_service.h"
#include "naim/control/interaction/interaction_service.h"

namespace naim::controller {

class InteractionHttpExecutorFactory final {
 public:
  using ResolveRequestContextFn =
      std::function<std::optional<InteractionValidationError>(
          const PlaneInteractionResolution&,
          InteractionRequestContext*)>;

  explicit InteractionHttpExecutorFactory(
      const InteractionHttpSupport &support,
      InteractionRequestClass request_class = InteractionRequestClass::Background,
      int timeout_ms = 90000, const HttpRequest* stream_request = nullptr,
      bool dispatch_no_wait = false);
  // A background job: each model call waits for dispatch at most
  // `timeout_ms`, and never past `job_deadline`.
  InteractionHttpExecutorFactory(const InteractionHttpSupport &support, int timeout_ms,
                                 std::chrono::steady_clock::time_point job_deadline);

  InteractionPlaneResolver MakePlaneResolver() const;
  InteractionSessionExecutor MakeSessionExecutor() const;
  InteractionStreamSegmentExecutor MakeStreamSegmentExecutor() const;
  InteractionProxyExecutor MakeProxyExecutor(
      ResolveRequestContextFn resolve_request_context) const;
  InteractionStreamRequestResolver MakeStreamRequestResolver() const;
  InteractionStreamHttpRequestPreparationService MakeStreamRequestPreparationService(
      ResolveRequestContextFn resolve_request_context) const;
  InteractionStreamSessionExecutor MakeStreamSessionExecutor() const;

 private:
  const InteractionHttpSupport& support_;
  InteractionRequestClass request_class_;
  std::chrono::steady_clock::time_point deadline_;
  int timeout_ms_ = 90000;
  const HttpRequest* stream_request_ = nullptr;
  // Only the first model segment can report that no model call started.
  mutable bool dispatch_no_wait_ = false;
  std::optional<std::chrono::steady_clock::time_point> job_deadline_;
  // The dispatch deadline of the next model call.
  std::chrono::steady_clock::time_point DispatchDeadline() const;
  HttpResponse SendWithDispatch(
      const PlaneInteractionResolution &, const ControllerEndpointTarget &,
      const std::string &, const std::string &, const std::string &,
      const std::string &,
      const std::vector<std::pair<std::string, std::string>> &) const;
  InteractionStreamingUpstreamConnection
  OpenWithDispatch(const PlaneInteractionResolution &,
                   const ControllerEndpointTarget &, const std::string &,
                   const std::string &) const;
};

}  // namespace naim::controller
