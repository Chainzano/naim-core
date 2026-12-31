#pragma once

#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/interaction/interaction_types.h"

namespace naim::controller {

// A provided instant text request where the model can choose whether to use tools.
bool AllowsInstantToolGuidance(const DesiredState& desired_state,
                               const nlohmann::json& payload,
                               bool structured_output_json);

std::string BuildInteractionUpstreamBodyPayload(
    const PlaneInteractionResolution& resolution,
    nlohmann::json payload,
    bool force_stream,
    const ResolvedInteractionPolicy& resolved_policy,
    bool structured_output_json = false);

}  // namespace naim::controller
