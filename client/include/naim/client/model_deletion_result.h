#pragma once

#include <nlohmann/json.hpp>

namespace naim::client {

struct ModelDeletionResult {
  // false: the deletion ended with an error, for example "failed".
  bool completed = false;
  // The last state from the controller: the job of models.jobs, or the answer of
  // models.deletion.status.
  nlohmann::json deletion;
};

}  // namespace naim::client
