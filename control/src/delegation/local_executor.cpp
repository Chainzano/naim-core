#include "naim/control/delegation/local_executor.h"

#include <utility>

#include "naim/control/auth/mcp_keys.h"
#include "naim/control/delegation/task_delegation.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

using nlohmann::json;

LocalExecutor::LocalExecutor(std::string database, const LocalController& controller)
    : database_(std::move(database)), controller_(controller) {}

json LocalExecutor::Call(const json& profile, const std::string& method, const std::string& path,
                         const json& body) const {
  if (!controller_.IsReady()) {
    throw TaskDelegationError("executor_unavailable",
                              "The local Controller executor is unavailable.");
  }
  const auto user_id = profile.at("executor_user_id").get<int>();
  ControllerStore store(database_);
  const auto user = store.LoadUserById(user_id);
  if (!user || (user->role != "admin" && user->role != "training_operator")) {
    throw TaskDelegationError("executor_denied",
                              "The configured local executor account is unavailable.");
  }
  const auto key_id = profile.at("executor_key_id").get<std::string>();
  const auto key = McpKeys(database_).Read(key_id);
  const std::string module = path.starts_with("/api/v1/training/") ? "training"
                             : path.starts_with("/api/v1/planes/") ? "planes"
                                                                   : "models";
  if (key.at("owner_user_id") != user_id || !McpKeys::Allows(key, module, method != "GET")) {
    throw TaskDelegationError("executor_denied",
                              "The local executor key no longer grants the operation.");
  }
  const auto response = controller_.Send({user_id, key_id, method, path, body.dump()});
  if (response.status_code < 200 || response.status_code >= 300) {
    throw TaskDelegationError("executor_refused",
                              "The local Controller refused the task operation.");
  }
  return json::parse(response.body);
}

}  // namespace naim::controller
