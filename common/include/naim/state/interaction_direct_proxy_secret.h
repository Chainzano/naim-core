#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "naim/state/models.h"

namespace naim {

inline constexpr std::string_view kInteractionDirectProxyTokenEnvironment =
    "NAIM_INTERACTION_DIRECT_PROXY_TOKEN";

std::optional<std::string> FindInteractionDirectProxyToken(
    const DesiredState& state);

bool SetInteractionDirectProxyToken(
    DesiredState* state,
    const std::string& token);

void RemoveInteractionDirectProxyToken(DesiredState* state);

}  // namespace naim
