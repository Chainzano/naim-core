#pragma once

#include "naim/state/sqlite_store.h"
#include <cstdint>
#include <nlohmann/json.hpp>

namespace naim::controller {
class TrainingArtifacts;

nlohmann::json ValidateTrainingExecutor(const nlohmann::json &manifest);
std::uint64_t TrainingExecutorWriteEstimate(const nlohmann::json &disk,
                                            std::uint64_t input_bytes,
                                            std::uint64_t model_bytes,
                                            std::uint64_t checkpoint_bytes);
void ValidateTrainingRuntimeImage(const nlohmann::json &image);
nlohmann::json TrainingExecutors(ControllerStore &store);
nlohmann::json TrainingControlBlocks();
nlohmann::json TrainingPlans(const nlohmann::json &executors);
nlohmann::json GenerateTrainingPlan(
    const nlohmann::json &executors, const std::string &id,
    const nlohmann::json &parameters,
    const nlohmann::json &resources = nlohmann::json::object());
nlohmann::json TrainingArtifactResources(ControllerStore &store);
nlohmann::json TrainingArtifact(ControllerStore &store, const std::string &id);
nlohmann::json TrainingArtifactOutput(ControllerStore &store,
                                       const nlohmann::json &stage,
                                       const std::string &key);
nlohmann::json TrainingExecutorBlocks(const nlohmann::json &executors);
nlohmann::json TrainingExecutorParameters(const nlohmann::json &operation,
                                          const nlohmann::json &parameters);
nlohmann::json TrainingExecutorMounts(const nlohmann::json &operation,
                                      const nlohmann::json &parameters,
                                      const std::string &storage_root);

void PrepareTrainingExecutorInputs(ControllerStore &store,
                                   const std::string &node,
                                   const std::string &root,
                                   nlohmann::json &inputs,
                                   nlohmann::json &configuration, bool gpu,
                                   TrainingArtifacts *versions = nullptr);

nlohmann::json TrainingExecutorOperation(const nlohmann::json &executors,
                                         const std::string &block_type);

} // namespace naim::controller
