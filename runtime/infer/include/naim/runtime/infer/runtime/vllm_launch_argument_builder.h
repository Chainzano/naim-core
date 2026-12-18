#pragma once

#include <optional>
#include <string>
#include <vector>

#include "naim/runtime/infer/runtime/infer_runtime_types.h"

namespace naim::infer {

std::string BuildVllmRuntimePythonPath(const std::string &hook_path,
                                       const std::string &existing_python_path);

bool IsVllmTurboQuantKvCacheDtype(const std::string &value);

std::string ResolveVllmFlashInferWorkspaceBase(const RuntimeConfig &config);

class VllmLaunchArgumentBuilder final {
public:
  std::vector<std::string>
  Build(const RuntimeConfig &config, const std::string &model_ref,
        const std::optional<std::string> &served_model_name,
        bool use_fp8_scale_artifact, bool use_turboquant_kv_cache) const;
};

} // namespace naim::infer
