#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/runtime/infer/runtime/infer_runtime_types.h"

namespace naim::infer {

// A llama.cpp plane with enable_prefix_caching=false keeps no prompt of one
// request for the next one. llama-server starts without the prompt cache and
// without the host memory cache, and the gateway sets cache_prompt=false in
// each chat request, so a caller cannot turn the cache on again. Managed
// inference requires this isolation.
class LlamaPromptCachePolicy final {
 public:
  std::vector<std::string> LaunchArgs(const RuntimeConfig& config) const;
  void ApplyToRequest(const RuntimeConfig& config, nlohmann::json* payload) const;
};

}  // namespace naim::infer
