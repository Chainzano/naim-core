#include "naim/runtime/infer/runtime/llama_prompt_cache_policy.h"

namespace naim::infer {

std::vector<std::string> LlamaPromptCachePolicy::LaunchArgs(
    const RuntimeConfig& config) const {
  if (config.enable_prefix_caching) {
    return {};
  }
  // --cache-ram 0 also stops the save of idle slots to host memory.
  return {"--no-cache-prompt", "--cache-ram", "0"};
}

void LlamaPromptCachePolicy::ApplyToRequest(
    const RuntimeConfig& config, nlohmann::json* payload) const {
  if (config.runtime_engine == "llama.cpp" && !config.enable_prefix_caching) {
    (*payload)["cache_prompt"] = false;
  }
}

}  // namespace naim::infer
