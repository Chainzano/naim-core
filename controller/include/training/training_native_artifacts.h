#pragma once

#include "naim/state/sqlite_store.h"
#include <nlohmann/json.hpp>

namespace naim::controller {
nlohmann::json TrainingNativeArtifactSources(ControllerStore &store);
nlohmann::json ResolveTrainingNativeArtifactSource(ControllerStore &store,
                                                   const std::string &id,
                                                   const std::string &node);
} // namespace naim::controller
