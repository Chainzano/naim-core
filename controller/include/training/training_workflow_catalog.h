#pragma once
#include <nlohmann/json.hpp>
namespace naim::controller {
nlohmann::json TrainingWorkflowCatalog();
nlohmann::json ValidateTrainingWorkflow(const nlohmann::json &graph);
} // namespace naim::controller
