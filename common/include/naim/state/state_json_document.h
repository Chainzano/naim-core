#pragma once

#include <nlohmann/json_fwd.hpp>

#include "naim/state/models.h"

namespace naim {

nlohmann::json DesiredStateDocument(const DesiredState& state);
DesiredState ReadDesiredStateDocument(const nlohmann::json& document);

}  // namespace naim
