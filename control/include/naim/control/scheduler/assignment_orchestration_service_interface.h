#pragma once

#include <optional>
#include <string>

#include "naim/control/infra/controller_action.h"

namespace naim {

enum class NodeAvailability : int;

}  // namespace naim

namespace naim::controller {

class IAssignmentOrchestrationService {
 public:
  virtual ~IAssignmentOrchestrationService() = default;

  virtual int SetNodeAvailability(
      std::ostream& out,
      const std::string& db_path,
      const std::string& node_name,
      naim::NodeAvailability availability,
      const std::optional<std::string>& status_message) const = 0;
  virtual int RetryHostAssignment(
      std::ostream& out,
      const std::string& db_path,
      int assignment_id) const = 0;
  virtual ControllerActionResult ExecuteRetryHostAssignmentAction(
      const std::string& db_path,
      int assignment_id) const = 0;
};

}  // namespace naim::controller
