#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "naim/state/models.h"

namespace naim {

// One secret per plane for the calls between the controller and the plane
// services: the interaction direct proxy, the skills catalog sync and the
// skill runner. The controller keeps it in the setting
// `plane_runtime_token:<plane>` and puts it only into host assignments. The
// stored desired state and the hostd observations never hold it.
inline constexpr std::string_view kPlaneRuntimeTokenEnvironment =
    "NAIM_PLANE_RUNTIME_TOKEN";
// The skill runner reads the plane token under its own service name.
inline constexpr std::string_view kSkillRunnerTokenEnvironment =
    "NAIM_SKILL_RUNNER_TOKEN";

// The roles that get the token: skills, skill-runner and interaction.
bool UsesPlaneRuntimeToken(InstanceRole role);

std::optional<std::string> FindPlaneRuntimeToken(const DesiredState& state);

// Sets the token on every instance that uses it. Returns false when the state
// has no such instance.
bool SetPlaneRuntimeToken(DesiredState* state, const std::string& token);

// Also removes the plane link keys.
void RemovePlaneRuntimeToken(DesiredState* state);

// The key of the plane links (PlaneLinkSpec::key): HMAC-SHA256 of a fixed
// label with the plane runtime token. A link service never gets the token.
std::string PlaneLinkKey(const std::string& plane_runtime_token);

// Compares a presented token with the plane token in constant time.
bool PlaneRuntimeTokenMatches(std::string_view presented, std::string_view expected);

}  // namespace naim
