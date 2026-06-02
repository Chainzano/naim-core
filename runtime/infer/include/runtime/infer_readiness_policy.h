#pragma once

#include <string>

#include "runtime/infer_runtime_types.h"

namespace naim::infer {

inline bool RuntimeStatusRequiresReplicaTopologyReady(
    const RuntimeConfig& config,
    const std::string& backend) {
  if (backend == "llama-rpc-head" && config.replica_upstreams.empty()) {
    return false;
  }
  return true;
}

}  // namespace naim::infer
