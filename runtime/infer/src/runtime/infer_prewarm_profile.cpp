#include "naim/runtime/infer/runtime/infer_prewarm_profile.h"
#include <stdexcept>

namespace naim::infer::prewarm_support {

nlohmann::json BuildPrewarmRequests(const nlohmann::json& profile,
                                   const std::string& model_id,
                                   bool tool_calls_enabled) {
  using nlohmann::json;
  if (model_id.empty() || !profile.is_object() || profile.value("version", 0) != 1 ||
      !profile.contains("requests") || !profile.at("requests").is_array() ||
      profile.at("requests").empty() || profile.at("requests").size() > 16)
    throw std::runtime_error("invalid inference prewarm profile");
  auto requests = profile.at("requests");
  for (auto& request : requests) {
    const auto path = request.value("path", std::string{});
    if ((path != "/v1/completions" && path != "/v1/chat/completions") ||
        !request.contains("body") || !request.at("body").is_object())
      throw std::runtime_error("invalid inference prewarm request");
    auto& body = request.at("body");
    const auto max_tokens = body.value("max_tokens", 0);
    if (max_tokens < 1 || max_tokens > 256 || body.dump().size() > 65536)
      throw std::runtime_error("inference prewarm request exceeds its bounds");
    body["model"] = model_id;
    body["stream"] = false;
    if (!tool_calls_enabled) {
      for (const auto* field : {"tools", "tool_choice", "parallel_tool_calls"})
        body.erase(field);
    }
  }
  return requests;
}

bool IsSuccessfulPrewarmResponse(const nlohmann::json& response) {
  if (!response.is_object() || !response.contains("choices") ||
      !response.at("choices").is_array() || response.at("choices").empty() ||
      !response.contains("usage") || !response.at("usage").is_object())
    return false;
  const auto& usage = response.at("usage");
  return usage.contains("completion_tokens") && usage.at("completion_tokens").is_number_integer() &&
         usage.at("completion_tokens").get<std::int64_t>() > 0;
}

} // namespace naim::infer::prewarm_support
