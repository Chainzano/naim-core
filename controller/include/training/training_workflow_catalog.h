#pragma once
#include "naim/state/sqlite_store.h"
#include <nlohmann/json.hpp>
namespace naim::controller {
nlohmann::json TrainingWorkflowCatalog();
nlohmann::json TrainingWorkflowBudget(ControllerStore &store,
                                      const nlohmann::json &run);
nlohmann::json ValidateTrainingWorkflow(const nlohmann::json &graph);
} // namespace naim::controller
