#pragma once

#include <map>
#include <string>

#include <nlohmann/json.hpp>

namespace naim::controller {

// The work order of a plane office: the fixed agents of each role and two
// limits. It changes only the fields that the request names.
class OfficeWorkOrder final {
 public:
  // Reads {agents, max_agents, max_active_workers}; each field is optional.
  // Throws std::invalid_argument.
  static OfficeWorkOrder Read(const nlohmann::json& body);

  // True when the order gives agents to a role that `office`, the office
  // section of the desired state, does not have.
  bool NeedsOfficeRoles(const nlohmann::json& office) const;

  // Changes `office`. A new role comes from `office_roles`, the roles of the
  // running office: only a role that a person approved. Throws
  // std::invalid_argument for an unknown role.
  void ApplyTo(nlohmann::json* office, const nlohmann::json& office_roles) const;

 private:
  static nlohmann::json* FindRole(nlohmann::json* office, const std::string& name);
  static nlohmann::json NewRole(const std::string& name, const nlohmann::json& office,
                                const nlohmann::json& office_roles);

  // 0: the office starts agents of the role when tasks wait.
  std::map<std::string, int> agents_;
  nlohmann::json limits_ = nlohmann::json::object();
};

}  // namespace naim::controller
