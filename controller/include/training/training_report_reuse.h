#pragma once
#include "naim/state/sqlite_store.h"
#include <nlohmann/json.hpp>
#include <optional>

namespace naim::controller {
// Match immutable inputs and the complete execution recipe, not file paths or
// display names. Only declared evaluation operations with report outputs
// qualify.
std::optional<nlohmann::json>
TrainingReportReuseIdentity(const nlohmann::json &job);
std::optional<nlohmann::json>
FindReusableTrainingReport(ControllerStore &store, const nlohmann::json &run,
                           const nlohmann::json &job);
} // namespace naim::controller
