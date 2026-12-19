#include "naim/control/training/training_budget_exchange.h"

#include <stdexcept>
#include <utility>

#include "naim/control/training/training_budget.h"
#include "naim/control/training/training_controller_checks.h"

namespace naim::controller {

using nlohmann::json;

TrainingBudgetExchange::TrainingBudgetExchange(std::string db_path, naim::ControllerStore& store)
    : db_path_(std::move(db_path)), store_(store) {}

ServiceResult TrainingBudgetExchange::Exchange(const std::string& node_name,
                                               const json& body) const {
  const auto assignment_id = body.at("assignment_id").get<int>();
  const auto assignment = store_.LoadHostAssignment(assignment_id);
  if (!assignment.has_value() || assignment->node_name != node_name ||
      assignment->assignment_type != "model-training-run") {
    return Refusal(ServiceOutcome::NotFound, "Training assignment not found for this node.");
  }
  const auto payload = json::parse(assignment->desired_state_json);
  const auto config = payload.at("training_config");
  const auto lease_id = body.at("lease_id").get<std::string>();
  if (config.value("gpu_lease_id", std::string{}) != lease_id) {
    return Refusal(ServiceOutcome::NotFound, "GPU lease not found for this assignment.");
  }
  if (config.contains("controller_budget_source")) {
    return ServiceResult{
        ServiceOutcome::Ok,
        TrainingControllerChecks(db_path_, "").WorkerBudget(node_name, assignment_id, body)};
  }
  TrainingBudgetLedger ledger(db_path_);
  const auto lease = ledger.Lease(lease_id);
  if (lease.at("node_name") != node_name || lease.at("job_id") != payload.at("job_id") ||
      lease.at("gpu_count") != config.at("gpu_ids").size() ||
      lease.at("budget_id") != config.at("experiment_budget_id")) {
    return Refusal(ServiceOutcome::Conflict, "The GPU lease does not match the assigned work.");
  }
  const auto action = body.at("action").get<std::string>();
  json result;
  if (action == "activate") {
    if (assignment->status != naim::HostAssignmentStatus::Claimed) {
      return Refusal(ServiceOutcome::Conflict, "Claim the assignment before GPU allocation.");
    }
    result = ledger.Activate(lease_id, assignment_id, node_name);
  } else if (action == "release_unstarted") {
    if (!body.at("gpu_ms").is_number_integer() || body.at("gpu_ms") != 0) {
      throw std::invalid_argument("An unstarted GPU receipt must report zero use.");
    }
    result = ledger.ReleaseUnstarted(lease_id, assignment_id, node_name, body.at("receipt_id"));
  } else if (action == "observe" || action == "settle") {
    if (!body.at("gpu_ms").is_number_integer()) {
      throw std::invalid_argument("Send GPU allocation time as integer milliseconds.");
    }
    result = action == "observe"
                 ? ledger.Observe(lease_id, assignment_id, body.at("gpu_ms"))
                 : ledger.Settle(lease_id, assignment_id, body.at("gpu_ms"), body.at("receipt_id"));
  } else {
    throw std::invalid_argument(
        "Use activate, observe, settle, or release_unstarted for a GPU lease.");
  }
  return ServiceResult{ServiceOutcome::Ok, json{{"lease", result}}};
}

ServiceResult TrainingBudgetExchange::Refusal(ServiceOutcome outcome, const std::string& message) {
  return ServiceResult{outcome, json{{"message", message}}};
}

}  // namespace naim::controller
