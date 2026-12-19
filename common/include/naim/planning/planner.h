#pragma once

#include <optional>
#include <string>
#include <vector>

#include "naim/settings/compose_settings.h"
#include "naim/state/models.h"

namespace naim {

std::vector<NodeComposePlan> BuildNodeComposePlans(
    const DesiredState& state,
    const ComposeSettings& settings);
std::optional<NodeComposePlan> FindNodeComposePlan(
    const DesiredState& state,
    const std::string& node_name,
    const ComposeSettings& settings);

}  // namespace naim
