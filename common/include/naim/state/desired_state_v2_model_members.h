#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/state/models.h"

namespace naim {

// A multi-model plane lists its additional models in the desired-state v2
// `models` array. The top-level `model`, `runtime`, `infer`, `worker` and
// `resources.worker` blocks are the primary model. The controller realizes
// each entry as a member plane with the existing single-model pipeline, so
// every model gets its own infer and worker containers and GPU placement.
inline constexpr const char* kPrimaryPlaneModelName = "primary";
inline constexpr const char* kModelMemberPlaneSeparator = "--";

std::string ModelMemberPlaneName(const std::string& parent_plane, const std::string& model_name);

// The names of the `models` entries, in list order.
std::vector<std::string> ModelMemberNames(const nlohmann::json& parent_v2);

// The desired-state v2 payload of each `models` entry, in list order. A member
// is a copy of the parent without its applications, skills, hooks, browsing
// and voice features; the entry fields replace the model and merge into the
// runtime, infer, worker, resources.worker, placement and network blocks.
std::vector<nlohmann::json> DeriveModelMemberDesiredStatesV2(const nlohmann::json& parent_v2);

// The member plane that serves a request to a parent plane: the model of the
// requested interaction profile, or the `models` entry whose served model name
// or name equals the request `model`. Empty when the primary model serves it.
std::string ResolveModelMemberPlane(const DesiredState& parent,
                                    const nlohmann::json& request_payload);

}  // namespace naim
