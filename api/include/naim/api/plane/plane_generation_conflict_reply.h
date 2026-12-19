#pragma once

#include <nlohmann/json.hpp>

#include "naim/state/plane_generation_conflict.h"

namespace naim::controller {

// The answer 409 to a change that does not have the current generation.
class PlaneGenerationConflictReply final {
 public:
  static constexpr int kStatus = 409;

  static nlohmann::json Payload(const naim::PlaneGenerationConflict& conflict) {
    return {{"status", "generation_conflict"},
            {"message", conflict.what()},
            {"details", {{"generation", conflict.Current()}}}};
  }
};

}  // namespace naim::controller
