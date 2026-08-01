#pragma once

#include <optional>
#include <string>
#include <vector>

#include "runtime/infer_runtime_types.h"

namespace naim::infer {

class VllmLaunchArgumentBuilder final {
 public:
  std::vector<std::string> Build(
      const RuntimeConfig& config,
      const std::string& model_ref,
      const std::optional<std::string>& served_model_name,
      bool use_fp8_scale_artifact,
      bool use_turboquant_kv_cache) const;
};

}  // namespace naim::infer
