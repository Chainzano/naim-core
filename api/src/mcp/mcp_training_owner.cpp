#include "naim/api/mcp/mcp_training_owner.h"

#include <stdexcept>

#include "naim/control/training/training_ownership.h"

namespace naim::controller {

using Json = nlohmann::json;

McpTrainingOwner::McpTrainingOwner(ControllerStore& store, int owner_user_id)
    : store_(store), owner_user_id_(owner_user_id) {}

bool McpTrainingOwner::Check(const std::string& operation, const Json& arguments) const {
  if (operation == "training.runs.compare") {
    CheckRuns(arguments.at("body").at("run_ids"));
    return true;
  }
  if (operation == "training.budget.create") {
    CheckBudgetOwner(arguments.at("body"));
    return true;
  }
  if (operation.starts_with("training.jobs.") && arguments.contains("id")) {
    if (!OwnsJob(RunOwners(), arguments.at("id"))) {
      throw std::out_of_range("Training job not found for this owner.");
    }
    return true;
  }
  return false;
}

void McpTrainingOwner::Filter(const std::string& operation, Json& result) const {
  if (operation == "training.jobs.list" && result.contains("jobs")) {
    const auto run_owners = RunOwners();
    auto& jobs = result["jobs"].get_ref<Json::array_t&>();
    std::erase_if(jobs, [&](const Json& job) { return !OwnsJob(run_owners, job.at("id")); });
  }
  if (operation == "training.budgets.list" && result.contains("budgets")) {
    auto& budgets = result["budgets"].get_ref<Json::array_t&>();
    std::erase_if(budgets, [&](const Json& budget) {
      return budget.at("owner_user_id") != owner_user_id_ &&
             budget.at("creator_user_id") != owner_user_id_;
    });
  }
}

void McpTrainingOwner::CheckRuns(const Json& run_ids) const {
  for (const auto& id : run_ids) {
    const auto run = store_.LoadModelTrainingRun(id);
    if (!run || TrainingOwnership::RunOwner(Json::parse(run->payload_json)) != owner_user_id_) {
      throw std::out_of_range("Training run not found for this owner.");
    }
  }
}

void McpTrainingOwner::CheckBudgetOwner(const Json& budget) const {
  const auto name = budget.value("owner_username", std::string{});
  const auto owner = store_.LoadUserById(owner_user_id_);
  if (!name.empty() && (!owner || owner->username != name)) {
    throw std::invalid_argument("An MCP key creates a budget only for its owner.");
  }
}

bool McpTrainingOwner::OwnsJob(const std::map<std::string, int>& run_owners,
                               const std::string& job_id) const {
  const auto run_owner = run_owners.find(job_id);
  return owner_user_id_ == (run_owner != run_owners.end()
                                ? run_owner->second
                                : store_.LoadModelTrainingJobOwner(job_id));
}

std::map<std::string, int> McpTrainingOwner::RunOwners() const {
  std::map<std::string, int> owners;
  for (const auto& record : store_.LoadModelTrainingRunSummaries()) {
    const auto run = Json::parse(record.payload_json);
    for (const auto& stage : run.at("stages")) {
      // A reused stage only reads the result of its job.
      if (stage.value("reused", false)) {
        continue;
      }
      for (const auto& id : stage.at("job_ids")) {
        owners.emplace(id.get<std::string>(), TrainingOwnership::RunOwner(run));
      }
    }
  }
  return owners;
}

}  // namespace naim::controller
