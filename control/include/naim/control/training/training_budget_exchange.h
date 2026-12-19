#pragma once

#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/infra/service_result.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The GPU lease of a training assignment: the node that has the assignment
// activates the lease, reports the GPU time and returns the lease.
class TrainingBudgetExchange final {
 public:
  TrainingBudgetExchange(std::string db_path, naim::ControllerStore& store);

  // `node_name` is the node that asks. Also throws the errors of
  // TrainingBudgetLedger.
  ServiceResult Exchange(const std::string& node_name, const nlohmann::json& body) const;

 private:
  static ServiceResult Refusal(ServiceOutcome outcome, const std::string& message);

  std::string db_path_;
  naim::ControllerStore& store_;
};

}  // namespace naim::controller
