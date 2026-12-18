#pragma once

#include "naim/state/sqlite_store.h"
#include <nlohmann/json.hpp>
#include <string>

namespace naim::controller {

nlohmann::json TrainingStageExecutors(const nlohmann::json &run,
                                      const std::string &block);
nlohmann::json
TrainingExecutorRecoveryVersions(const nlohmann::json &registered,
                                 const nlohmann::json &configuration);
nlohmann::json
ResolveTrainingExecutorUpdate(ControllerStore &store,
                              const nlohmann::json &configuration,
                              const std::string &digest);
// Validate every affected action before changing any pending executor binding.
void UpdatePendingTrainingExecutors(nlohmann::json &run,
                                    const std::string &source,
                                    const nlohmann::json &original,
                                    const nlohmann::json &selected,
                                    int actor_user_id);

// Recovery uses saved, registered outputs from earlier attempts of this action.
nlohmann::json TrainingRecoveryOptions(ControllerStore &store,
                                       const nlohmann::json &stage,
                                       const nlohmann::json &job);
nlohmann::json ResolveTrainingRecoveryInput(ControllerStore &store,
                                            const nlohmann::json &stage,
                                            const nlohmann::json &configuration,
                                            const std::string &node,
                                            const std::string &mode,
                                            const std::string &version);
nlohmann::json TrainingRecoverySourceConfiguration(ControllerStore &store,
                                                   const nlohmann::json &stage,
                                                   const std::string &version);
std::string TrainingRecoveryPort(const nlohmann::json &configuration,
                                 const nlohmann::json &artifact,
                                 const std::string &mode);

} // namespace naim::controller
