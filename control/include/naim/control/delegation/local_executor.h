#pragma once

#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/delegation/local_controller.h"

namespace naim::controller {

// Does an operation of this Controller for a task, with the account and the MCP
// key of the executor profile.
class LocalExecutor final {
 public:
  LocalExecutor(std::string database, const LocalController& controller);

  // Throws TaskDelegationError when the account or the key does not permit the
  // operation, or when the Controller refuses it.
  nlohmann::json Call(const nlohmann::json& profile, const std::string& method,
                      const std::string& path, const nlohmann::json& body) const;

 private:
  std::string database_;
  const LocalController& controller_;
};

}  // namespace naim::controller
