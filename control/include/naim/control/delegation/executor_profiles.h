#pragma once

#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/infra/service_result.h"

namespace naim::controller {

// The executor profiles that an administrator saved on this Controller.
class ExecutorProfiles final {
 public:
  explicit ExecutorProfiles(std::string database);

  // The stored profiles that are valid. A profile that is not valid is logged
  // and left out, so it does not stop the other executors. `left_out` gets the
  // index and the error of each.
  nlohmann::json Load(nlohmann::json* left_out = nullptr) const;
  // The profile of a capability. Throws TaskDelegationError "executor_revoked"
  // when the administrator changed or removed it.
  nlohmann::json Find(const nlohmann::json& capability) const;
  // True when a profile permits the user to start the task. It also checks the
  // input of the task and throws as ExecutorProfile::BuildRequest.
  bool Permits(int user_id, const nlohmann::json& task) const;
  // Checks the selected profile against its current local permissions.
  bool PermitsCapability(int user_id, const nlohmann::json& capability) const;
  // Replaces all profiles with a JSON list.
  ServiceResult Replace(const std::string& text) const;

 private:
  std::string database_;
};

}  // namespace naim::controller
