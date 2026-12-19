#include "naim/control/office/office_work_order.h"

#include <algorithm>
#include <stdexcept>

namespace naim::controller {

using nlohmann::json;

namespace {

constexpr int kMaxRoleAgents = 16;
constexpr int kDefaultPriority = 100;

}  // namespace

OfficeWorkOrder OfficeWorkOrder::Read(const json& body) {
  if (!body.is_object() || body.empty()) {
    throw std::invalid_argument(
        "the body needs one or more of agents, max_agents and max_active_workers");
  }
  OfficeWorkOrder order;
  for (const auto& [field, value] : body.items()) {
    if (field == "max_agents" || field == "max_active_workers") {
      // The validator of the desired state checks the range.
      order.limits_[field] = value;
    } else if (field != "agents") {
      throw std::invalid_argument("a work order has no field " + field);
    } else if (!value.is_object()) {
      throw std::invalid_argument("agents must map role names to a number of agents");
    }
  }
  const json agents = body.value("agents", json::object());
  for (const auto& [name, count] : agents.items()) {
    if (!count.is_number_integer() || count < 0 || count > kMaxRoleAgents) {
      throw std::invalid_argument("agents." + name + " must be an integer from 0 to " +
                                  std::to_string(kMaxRoleAgents));
    }
    order.agents_[name] = count.get<int>();
  }
  return order;
}

bool OfficeWorkOrder::NeedsOfficeRoles(const json& office) const {
  json stored = office;
  return std::any_of(agents_.begin(), agents_.end(), [&](const auto& entry) {
    return entry.second > 0 && FindRole(&stored, entry.first) == nullptr;
  });
}

void OfficeWorkOrder::ApplyTo(json* office, const json& office_roles) const {
  for (const auto& [name, count] : agents_) {
    auto* role = FindRole(office, name);
    if (role == nullptr && count > 0) {
      const json created = NewRole(name, *office, office_roles);
      auto& roles = (*office)["roles"];
      roles.push_back(created);
      role = &roles.back();
    }
    if (role == nullptr) {
      continue;
    }
    if (count > 0) {
      (*role)["agents"] = count;
    } else {
      role->erase("agents");
    }
  }
  for (const auto& [name, value] : limits_.items()) {
    (*office)["limits"][name] = value;
  }
}

json* OfficeWorkOrder::FindRole(json* office, const std::string& name) {
  if (!office->contains("roles")) {
    return nullptr;
  }
  auto& roles = office->at("roles");
  const auto found = std::find_if(roles.begin(), roles.end(), [&](const json& role) {
    return role.value("name", std::string()) == name;
  });
  return found == roles.end() ? nullptr : &*found;
}

json OfficeWorkOrder::NewRole(const std::string& name, const json& office,
                              const json& office_roles) {
  const auto found =
      std::find_if(office_roles.begin(), office_roles.end(), [&](const json& role) {
        return role.value("name", std::string()) == name && role.value("approved", 0) == 1;
      });
  if (found == office_roles.end()) {
    throw std::invalid_argument("the office has no approved role " + name);
  }
  json role{{"name", name},
            {"prompt", found->value("prompt", std::string())},
            {"tools", json::array()}};
  // The desired state can name only its own tools, not the built-in ones.
  const json tools = office.value("tools", json::object());
  for (const auto& tool : found->value("tools", json::array())) {
    if (tool.is_string() && tools.contains(tool.get<std::string>())) {
      role["tools"].push_back(tool);
    }
  }
  if (const auto priority = found->value("priority", kDefaultPriority);
      priority != kDefaultPriority) {
    role["priority"] = priority;
  }
  return role;
}

}  // namespace naim::controller
