#include "naim/control/interaction/managed_inference_policy.h"

namespace naim::controller {

bool ManagedInferencePolicy::IsRuntimeReady(
    const PlaneInteractionResolution &resolution) const {
  const auto &inference = resolution.desired_state.inference;
  // vLLM: --no-enable-prefix-caching. llama.cpp: no prompt cache in the server
  // and cache_prompt=false in each request (infer gateway). Each sequence keeps
  // its own KV cache, so max_num_seqs > 1 runs requests at the same time and
  // gives no request the data of another.
  const bool isolated_engine =
      inference.runtime_engine == "vllm" || inference.runtime_engine == "llama.cpp";
  return resolution.status_payload.value("ready", false) &&
         resolution.desired_state.protected_plane && isolated_engine &&
         !inference.enable_prefix_caching && inference.max_num_seqs >= 1 &&
         resolution.status_payload.value("replica_groups_expected", 0) == 1 &&
         resolution.target.has_value() &&
         !resolution.target->route_via_hostd_proxy;
}

} // namespace naim::controller
