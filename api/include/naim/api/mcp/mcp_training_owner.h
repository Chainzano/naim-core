#pragma once

#include <map>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/state/sqlite_store.h"

namespace naim::controller {

// An MCP key sees and changes only the training jobs, the compared runs and the
// budgets of its owner, also if the owner is an administrator.
class McpTrainingOwner final {
 public:
  McpTrainingOwner(ControllerStore& store, int owner_user_id);

  // Refuses the objects of another user. false: the operation has other rules.
  bool Check(const std::string& operation, const nlohmann::json& arguments) const;
  // Removes the entries of other users from a list.
  void Filter(const std::string& operation, nlohmann::json& result) const;

 private:
  void CheckRuns(const nlohmann::json& run_ids) const;
  void CheckBudgetOwner(const nlohmann::json& budget) const;
  bool OwnsJob(const std::map<std::string, int>& run_owners, const std::string& job_id) const;
  // The owner of the run for each job that belongs to a run.
  std::map<std::string, int> RunOwners() const;

  ControllerStore& store_;
  int owner_user_id_;
};

}  // namespace naim::controller
