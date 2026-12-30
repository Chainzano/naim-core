#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "naim/state/models.h"

namespace naim {

inline bool IsSupportedVllmKvCacheDtype(std::string_view value) {
  return value == "auto" || value == "fp8" || value == "fp8_e4m3" || value == "fp8_e5m2";
}

std::string InferRuntimeConfigRelativePath(const std::string& infer_instance_name);
std::string InferRuntimeConfigControlPath(
    const std::string& control_root,
    const std::string& infer_instance_name);
std::string InferRuntimeStatusRelativePath(const std::string& infer_instance_name);
std::string InferRuntimeStatusControlPath(
    const std::string& control_root,
    const std::string& infer_instance_name);
int InferGatewayPort(const DesiredState& state, const std::string& instance_name);
std::vector<std::string> InferReplicaUpstreams(const InstanceSpec& infer);
std::string RenderInferRuntimeConfigJson(const DesiredState& state);
std::string RenderInferRuntimeConfigJsonForInstance(
    const DesiredState& state,
    const std::string& infer_instance_name);

}  // namespace naim
