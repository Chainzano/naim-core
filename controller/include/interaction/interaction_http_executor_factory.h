#pragma once

#include <chrono>
#include <functional>
#include <optional>

#include "interaction/interaction_http_support.h"
#include "interaction/interaction_service.h"
#include "interaction/interaction_stream_http_request_preparation_service.h"

namespace naim::controller {

class InteractionHttpExecutorFactory final {
 public:
  using ResolveRequestContextFn =
      std::function<std::optional<InteractionValidationError>(
          const PlaneInteractionResolution&,
          InteractionRequestContext*)>;

  explicit InteractionHttpExecutorFactory(
      const ::InteractionHttpSupport &support, bool interactive = false,
      int timeout_ms = 90000);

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
  const ::InteractionHttpSupport& support_;
  bool interactive_;
  std::chrono::steady_clock::time_point deadline_;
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
