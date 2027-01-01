#pragma once

#include "naim/runtime/interaction/interaction_runtime_server.h"

namespace naim::interaction_runtime {

int RelayDispatchClaim(const HttpRequest& request, const InteractionRuntimeConfig& config);

bool PrepareDispatchReservation(
    const HttpRequest& request, const InteractionRuntimeConfig& config,
    bool local_raw_execution, const std::string& body,
    std::vector<std::pair<std::string, std::string>>& headers);

}  // namespace naim::interaction_runtime
