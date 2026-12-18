#pragma once

#include <string>
#include <nlohmann/json.hpp>

namespace naim::infer::prewarm_support {

// Synthetic compute requests. No application actions are executed.
// Without tool calls in the runtime, tool fields are removed from chat
// requests: a vLLM server without a tool call parser refuses them.
nlohmann::json BuildPrewarmRequests(const nlohmann::json& profile,
                                   const std::string& model_id,
                                   bool tool_calls_enabled = true);
bool IsSuccessfulPrewarmResponse(const nlohmann::json& response);

} // namespace naim::infer::prewarm_support
