#pragma once

#include <string>

#include "naim/runtime/readiness_policy.h"
#include "runtime/infer_runtime_types.h"

namespace naim::infer {

inline bool RuntimeStatusRequiresReplicaTopologyReady(
    const RuntimeConfig& config,
    const std::string& backend) {
  if (backend == "llama-rpc-head" && config.replica_upstreams.empty()) {
    return false;
  }
  return naim::RuntimeRequiresWorkerTopology(config.runtime_engine,
                                             config.distributed_backend,
                                             !config.replica_upstreams.empty());
}

}  // namespace naim::infer
