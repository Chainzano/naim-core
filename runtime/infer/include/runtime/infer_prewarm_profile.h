#pragma once

#include <string>
#include <nlohmann/json.hpp>

namespace naim::infer::prewarm_support {

// Synthetic compute requests. No application actions are executed.
nlohmann::json BuildPrewarmRequests(const nlohmann::json& profile,
                                   const std::string& model_id);
bool IsSuccessfulPrewarmResponse(const nlohmann::json& response);

} // namespace naim::infer::prewarm_support
