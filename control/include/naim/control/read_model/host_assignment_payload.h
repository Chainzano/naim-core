#pragma once

#include <string_view>

#include <nlohmann/json.hpp>

#include "naim/state/sqlite_store.h"

namespace naim::controller {

// What a reader of the assignments sees of one row. A row is work for a
// plane, a request to a service on the node, or other work of the node.
class HostAssignmentPayload final {
 public:
  static nlohmann::json Of(const naim::HostAssignment& assignment);

 private:
  // Only these rows keep the desired state of a plane.
  static bool HasPlaneState(std::string_view assignment_type);
  static nlohmann::json InstanceCount(const naim::HostAssignment& assignment);
  // The progress of a request holds the answer for the user who sent it.
  static nlohmann::json Progress(const naim::HostAssignment& assignment);
};

}  // namespace naim::controller
