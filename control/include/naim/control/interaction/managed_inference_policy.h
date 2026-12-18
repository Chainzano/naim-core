#pragma once

#include "naim/control/interaction/interaction_types.h"

namespace naim::controller {

// Managed inference sends protected context to the model. The plane must be
// ready and protected, run one vLLM or llama.cpp replica without a prefix or
// prompt cache (no data of one request stays for the next or goes to a
// parallel one; max_num_seqs sets the parallel sequences), and be reached
// directly, so that a closed caller connection stops the request.
class ManagedInferencePolicy final {
public:
  bool IsRuntimeReady(const PlaneInteractionResolution &resolution) const;
};

} // namespace naim::controller
