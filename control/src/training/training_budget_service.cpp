#include "naim/control/training/training_budget_service.h"

#include <algorithm>
#include <mutex>
#include <stdexcept>
#include <utility>

#include "naim/control/auth/auth_support_service.h"
#include "naim/control/training/training_budget.h"
#include "naim/control/training/training_service.h"

namespace naim::controller {

using Json = nlohmann::json;

TrainingBudgetService::TrainingBudgetService(std::string db_path)
    : db_path_(std::move(db_path)) {}

std::optional<ServiceResult> TrainingBudgetService::CheckAccess(
    const AuthCredentials& caller) const {
  try {
    ControllerStore store(db_path_);
    const auto session = AuthSupportService().AuthenticateControllerUserSession(store, caller);
    if (session && (session->first.role == "admin" ||
                    session->first.role == "training_operator")) {
      return std::nullopt;
    }
    return ServiceResult{
        ServiceOutcome::Forbidden,
        {{"message", "Sign in as a Training operator to manage experiment budgets."}}};
  } catch (const std::exception& error) {
    return ServiceResult{ServiceOutcome::InternalError, {{"message", error.what()}}};
  }
}

ServiceResult TrainingBudgetService::List(const AuthCredentials& caller) const {
  return Run(caller, Action::List, {}, Json::object());
}

ServiceResult TrainingBudgetService::Create(const AuthCredentials& caller,
                                            const Json& body) const {
  return Run(caller, Action::Create, {}, body);
}

ServiceResult TrainingBudgetService::Read(const AuthCredentials& caller,
                                          const std::string& id) const {
  return Run(caller, Action::Read, id, Json::object());
}

ServiceResult TrainingBudgetService::Increase(const AuthCredentials& caller,
                                              const std::string& id,
                                              const Json& body) const {
  return Run(caller, Action::Increase, id, body);
}

ServiceResult TrainingBudgetService::History(const AuthCredentials& caller,
                                             const std::string& id) const {
  return Run(caller, Action::History, id, Json::object());
}

ServiceResult TrainingBudgetService::Leases(const AuthCredentials& caller,
                                            const std::string& id) const {
  return Run(caller, Action::Leases, id, Json::object());
}

ServiceResult TrainingBudgetService::IncompleteBody() {
  return ServiceResult{ServiceOutcome::Unprocessable,
                       {{"message", "Complete the budget name and numeric GPU-hour limit."}}};
}

ServiceResult TrainingBudgetService::Run(const AuthCredentials& caller,
                                         Action action,
                                         const std::string& id,
                                         const Json& body) const {
  std::lock_guard<std::recursive_mutex> lock(TrainingService::Mutex());
  try {
    if (auto denied = CheckAccess(caller)) {
      return *denied;
    }
    ControllerStore store(db_path_);
    const auto session = AuthSupportService().AuthenticateControllerUserSession(store, caller);
    return RunOwned(store, session->first, action, id, body);
  } catch (const TrainingBudgetConflict& error) {
    return ServiceResult{ServiceOutcome::Conflict, {{"message", error.what()}}};
  } catch (const Json::exception&) {
    return IncompleteBody();
  } catch (const std::out_of_range&) {
    return NotFound();
  } catch (const std::invalid_argument& error) {
    return ServiceResult{ServiceOutcome::Unprocessable, {{"message", error.what()}}};
  } catch (const std::exception& error) {
    return ServiceResult{ServiceOutcome::InternalError, {{"message", error.what()}}};
  }
}

ServiceResult TrainingBudgetService::RunOwned(ControllerStore& store,
                                              const UserRecord& user,
                                              Action action,
                                              const std::string& id,
                                              const Json& body) const {
  TrainingBudgetLedger ledger(db_path_);
  if (action == Action::List) {
    return ServiceResult{ServiceOutcome::Ok,
                         {{"budgets", ledger.List(user.id, user.role == "admin")}}};
  }
  if (action == Action::Create) {
    if (!body.at("limit_hours").is_number()) {
      throw std::invalid_argument("Enter a numeric GPU-hour limit.");
    }
    int owner = user.id;
    const auto name = body.value("owner_username", std::string{});
    if (!name.empty()) {
      const auto responsible = store.LoadUserByUsername(name);
      if (!responsible ||
          (responsible->role != "admin" && responsible->role != "training_operator")) {
        throw std::invalid_argument(
            "Choose an existing administrator or Training operator as the budget owner.");
      }
      owner = responsible->id;
    }
    return ServiceResult{
        ServiceOutcome::Created,
        {{"budget", ledger.Create(body.at("name"), body.at("limit_hours"), owner, user.id)}}};
  }
  if (!IsBudgetId(id)) {
    return NotFound();
  }
  const auto budget = ledger.Read(id);
  if (user.role != "admin" && budget.at("owner_user_id") != user.id &&
      budget.at("creator_user_id") != user.id) {
    return NotFound();
  }
  if (action == Action::History) {
    auto changes = ledger.History(id);
    for (auto& change : changes) {
      const auto actor = store.LoadUserById(change.at("actor_user_id"));
      change["actor_username"] =
          actor ? actor->username
          : change.at("actor_user_id") == 0
              ? "system"
              : "User " + std::to_string(change.at("actor_user_id").get<int>());
    }
    return ServiceResult{ServiceOutcome::Ok, {{"changes", changes}}};
  }
  if (action == Action::Leases) {
    auto leases = ledger.Leases(id);
    for (auto& lease : leases) {
      const auto job = store.LoadModelTrainingJob(lease.at("job_id"));
      lease["job_name"] = job ? job->output_name : lease.at("job_id").get<std::string>();
      const auto run = store.LoadModelTrainingRun(lease.at("run_id"));
      lease["run_name"] = run ? Json::parse(run->payload_json).value("output_name", "")
                              : lease.at("run_id").get<std::string>();
    }
    return ServiceResult{ServiceOutcome::Ok, {{"leases", leases}}};
  }
  if (action == Action::Read) {
    return ServiceResult{ServiceOutcome::Ok, {{"budget", budget}}};
  }
  if (!body.at("limit_hours").is_number()) {
    throw std::invalid_argument("Enter a numeric GPU-hour limit.");
  }
  return ServiceResult{ServiceOutcome::Ok,
                       {{"budget", ledger.Increase(id, body.at("limit_hours"), user.id)}}};
}

bool TrainingBudgetService::IsBudgetId(const std::string& id) {
  return id.size() == 32 && std::all_of(id.begin(), id.end(), [](unsigned char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}

ServiceResult TrainingBudgetService::NotFound() {
  return ServiceResult{ServiceOutcome::NotFound, {{"message", "Training budget not found."}}};
}

}  // namespace naim::controller
