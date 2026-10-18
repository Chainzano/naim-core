#pragma once
#include "naim/state/sqlite_store.h"
#include <nlohmann/json.hpp>
namespace naim::controller {
nlohmann::json TrainingWorkflowCatalog(
    const nlohmann::json &executors = nlohmann::json::array());
nlohmann::json TrainingWorkflowBudget(ControllerStore &store,
                                      const nlohmann::json &run);
nlohmann::json TrainingWorkflowEstimate(const nlohmann::json &graph,
                                        const nlohmann::json &executors,
                                        double budget_hours);
nlohmann::json ValidateTrainingWorkflow(
    const nlohmann::json &graph,
    const nlohmann::json &executors = nlohmann::json::array(),
    const nlohmann::json &stages = nlohmann::json::array());
} // namespace naim::controller
