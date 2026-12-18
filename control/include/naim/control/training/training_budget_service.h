#pragma once

#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "naim/control/auth/auth_credentials.h"
#include "naim/control/infra/service_result.h"
#include "naim/state/models.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The shared experiment budgets of Training. Each operation authenticates the
// caller and does the role and owner checks itself: an administrator or a
// Training operator may manage budgets, and only the administrator, the owner
// or the creator of a budget may read or change it.
class TrainingBudgetService final {
 public:
  static constexpr std::string_view kList = "training.budget.list";
  static constexpr std::string_view kCreate = "training.budget.create";
  static constexpr std::string_view kRead = "training.budget.read";
  static constexpr std::string_view kIncrease = "training.budget.increase";
  static constexpr std::string_view kHistory = "training.budget.history";
  static constexpr std::string_view kLeases = "training.budget.leases";

  explicit TrainingBudgetService(std::string db_path);

  // Nothing when the caller may manage budgets, else the Forbidden result.
  std::optional<ServiceResult> CheckAccess(const AuthCredentials& caller) const;

  // training.budget.list
  ServiceResult List(const AuthCredentials& caller) const;
  // training.budget.create: body fields name, limit_hours and the optional
  // owner_username.
  ServiceResult Create(const AuthCredentials& caller, const nlohmann::json& body) const;
  // training.budget.read
  ServiceResult Read(const AuthCredentials& caller, const std::string& id) const;
  // training.budget.increase: body field limit_hours.
  ServiceResult Increase(const AuthCredentials& caller,
                         const std::string& id,
                         const nlohmann::json& body) const;
  // training.budget.history
  ServiceResult History(const AuthCredentials& caller, const std::string& id) const;
  // training.budget.leases
  ServiceResult Leases(const AuthCredentials& caller, const std::string& id) const;

  // The result for a budget change that is not valid JSON.
  static ServiceResult IncompleteBody();

 private:
  enum class Action { List, Create, Read, Increase, History, Leases };

  ServiceResult Run(const AuthCredentials& caller,
                    Action action,
                    const std::string& id,
                    const nlohmann::json& body) const;
  ServiceResult RunOwned(ControllerStore& store,
                         const UserRecord& user,
                         Action action,
                         const std::string& id,
                         const nlohmann::json& body) const;
  static bool IsBudgetId(const std::string& id);
  static ServiceResult NotFound();

  std::string db_path_;
};

}  // namespace naim::controller
