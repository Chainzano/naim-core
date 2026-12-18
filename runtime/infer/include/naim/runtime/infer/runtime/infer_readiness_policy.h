#pragma once

#include <string>

#include "naim/runtime/readiness_policy.h"
#include "naim/runtime/infer/runtime/infer_runtime_types.h"

namespace naim::infer {

inline bool RuntimeStatusRequiresReplicaTopologyReady(
    const RuntimeConfig& config,
    const std::string& backend) {
  if ((backend == "llama-server" || backend == "llama-rpc-head") &&
      config.replica_upstreams.empty()) {
    return false;
  }
  return naim::RuntimeRequiresWorkerTopology(config.runtime_engine,
                                             config.distributed_backend,
                                             !config.replica_upstreams.empty());
}

// A dead model engine (for example vLLM after CUDA out of memory) can keep
// its HTTP server, and the gateway health of the container stays up: client
// requests then wait until their timeout. This watch counts upstream health
// failures in a row; at the limit the runtime stops and the container
// restart policy starts a new engine.
class UpstreamHealthWatch {
 public:
  explicit UpstreamHealthWatch(int failure_limit) : failure_limit_(failure_limit) {}
  // True when the runtime must stop after this check.
  bool Observe(bool healthy) {
    failures_ = healthy ? 0 : failures_ + 1;
    return failures_ >= failure_limit_;
  }
  int failures() const { return failures_; }

 private:
  int failure_limit_ = 1;
  int failures_ = 0;
};

}  // namespace naim::infer
