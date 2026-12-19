#pragma once

#include <chrono>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

#include "naim/client/client.h"
#include "naim/client/client_request.h"
#include "naim/client/model_deletion_result.h"

namespace naim::client {

// Deletes a model and waits until its files are deleted. The controller makes
// the plan of the deletion and does it as a job. The deletion of a saved
// training model completes only when a client reads its status.
class ModelDeletion final {
 public:
  // Starts the deletion. `client` must live longer than this object. Throws
  // ClientRefusedError or ClientTransportError.
  ModelDeletion(const Client& client, const std::string& model_id,
                std::chrono::milliseconds poll_interval = std::chrono::seconds{1});

  // Throws ClientRefusedError, or ClientTransportError if the controller does
  // not answer for some time. The deletion can continue then.
  ModelDeletionResult Wait() const;

 private:
  // The deletion in the answer to question_. nullopt: the controller does not
  // know it.
  std::optional<nlohmann::json> Find(const nlohmann::json& answer) const;

  const Client& client_;
  std::chrono::milliseconds poll_interval_;
  // The id of the job. null: the deletion of a saved training model.
  nlohmann::json job_id_;
  ClientRequest question_;
};

}  // namespace naim::client
