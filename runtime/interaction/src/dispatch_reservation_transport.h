#pragma once

#include "naim/runtime/interaction/interaction_runtime_server.h"

namespace naim::interaction_runtime {

int RelayDispatchEvent(const HttpRequest& request, const InteractionRuntimeConfig& config,
                       const char* event);

bool PrepareDispatchReservation(
    const HttpRequest& request, const InteractionRuntimeConfig& config,
    bool local_raw_execution, const std::string& body,
    std::vector<std::pair<std::string, std::string>>& headers);

}  // namespace naim::interaction_runtime
