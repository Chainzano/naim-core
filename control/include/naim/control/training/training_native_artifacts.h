#pragma once

#include "naim/state/sqlite_store.h"
#include <nlohmann/json.hpp>

namespace naim::controller {
nlohmann::json TrainingNativeArtifactSources(ControllerStore &store,
                                             const std::string &node = {},
                                             bool include_caches = true);
nlohmann::json TrainingStorageReuseHints(ControllerStore &store,
                                         const std::string &db_path,
                                         const std::string &node);
nlohmann::json ResolveTrainingNativeArtifactSource(ControllerStore &store,
                                                   const std::string &id,
                                                   const std::string &node);
} // namespace naim::controller
