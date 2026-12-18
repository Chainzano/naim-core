#pragma once
#include "naim/control/interaction/interaction_service.h"
namespace naim::controller {
using PublicResponseRunner = std::function<StreamedInteractionSegmentResult(
    const nlohmann::json &, int,
    const InteractionStreamSegmentExecutor::SendEventFn &)>;
InteractionSessionResult ExecutePublicResponseWithRunner(
    const PlaneInteractionResolution &resolution,
    const InteractionRequestContext &context,
    const ResolvedInteractionPolicy &policy, const PublicResponseRunner &run,
    const InteractionStreamSegmentExecutor::SendEventFn &send);
bool PublicResponseEnabled(const PlaneInteractionResolution &resolution);
std::optional<InteractionValidationError>
PreparePublicResponse(const PlaneInteractionResolution &resolution,
                      InteractionRequestContext *context);
InteractionSessionResult ExecutePublicResponse(
    const PlaneInteractionResolution &resolution,
    const InteractionRequestContext &context,
    const ResolvedInteractionPolicy &policy,
    const InteractionStreamSegmentExecutor &executor,
    const InteractionStreamSegmentExecutor::SendEventFn &send);
} // namespace naim::controller
