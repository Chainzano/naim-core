#include "naim/runtime/office/office_config.h"

#include <algorithm>

#include "naim/runtime/office/office_reflection_catalog.h"

namespace naim::office {

namespace {

using nlohmann::json;

std::vector<std::string> StringList(const json& value) {
  std::vector<std::string> result;
  if (!value.is_array()) {
    return result;
  }
  for (const auto& item : value) {
    if (item.is_string()) {
      result.push_back(item.get<std::string>());
    }
  }
  return result;
}

int LimitValue(const json& limits, const char* name, int fallback) {
  return limits.contains(name) && limits.at(name).is_number_integer() ? limits.at(name).get<int>()
                                                                     : fallback;
}

// The `allow` list of an `office.policies` entry.
std::vector<OfficeConfig::AllowRule> AllowRules(const json& policy) {
  std::vector<OfficeConfig::AllowRule> result;
  for (const auto& rule : policy.value("allow", json::array())) {
    if (!rule.is_object()) {
      continue;
    }
    OfficeConfig::AllowRule parsed{rule.value("tool", std::string()), {}};
    const auto arguments = rule.value("arguments", json::object());
    for (const auto& [key, values] : arguments.items()) {
      parsed.arguments[key] = StringList(values);
    }
    result.push_back(std::move(parsed));
  }
  return result;
}

json AllowRulesJson(const std::vector<OfficeConfig::AllowRule>& rules) {
  json result = json::array();
  for (const auto& rule : rules) {
    result.push_back({{"tool", rule.tool}, {"arguments", rule.arguments}});
  }
  return result;
}

}  // namespace

OfficeConfig OfficeConfig::FromJson(const json& office, const std::vector<std::string>& modules) {
  OfficeConfig config;
  config.modules = modules;
  const json section = office.is_object() ? office : json::object();
  config.orchestrator_prompt =
      section.value("orchestrator", json::object()).value("prompt", std::string());
  const auto limits = section.value("limits", json::object());
  auto& l = config.limits;
  l.max_agents = LimitValue(limits, "max_agents", l.max_agents);
  l.max_active_workers = LimitValue(limits, "max_active_workers", l.max_active_workers);
  l.goal_token_budget = LimitValue(limits, "goal_token_budget", l.goal_token_budget);
  l.lease_seconds = LimitValue(limits, "lease_seconds", l.lease_seconds);
  l.max_turns = LimitValue(limits, "max_turns", l.max_turns);
  l.max_messages_per_task = LimitValue(limits, "max_messages_per_task", l.max_messages_per_task);
  l.loop_message_limit = LimitValue(limits, "loop_message_limit", l.loop_message_limit);
  l.max_tasks_per_goal = LimitValue(limits, "max_tasks_per_goal", l.max_tasks_per_goal);
  l.max_rounds = LimitValue(limits, "max_rounds", l.max_rounds);
  l.max_output_tokens = LimitValue(limits, "max_output_tokens", l.max_output_tokens);
  l.goal_max_age_seconds =
      LimitValue(limits, "goal_max_age_seconds", l.goal_max_age_seconds);
  l.approval_ttl_seconds =
      LimitValue(limits, "approval_ttl_seconds", l.approval_ttl_seconds);
  l.question_ttl_seconds =
      LimitValue(limits, "question_ttl_seconds", l.question_ttl_seconds);

  // items() refers to its object, so the object must outlive the loop.
  const auto tools = section.value("tools", json::object());
  for (const auto& [name, tool] : tools.items()) {
    if (!tool.is_object()) {
      continue;
    }
    config.tools[name] = Tool{name, tool.value("effect", std::string("dangerous")),
                              tool.value("description", std::string()),
                              tool.value("parameters", json::object()),
                              tool.value("risk", std::string("high")),
                              std::string()};
  }
  for (const auto& role : section.value("roles", json::array())) {
    if (role.is_object()) {
      config.roles.push_back(Role{role.value("name", std::string()),
                                  role.value("prompt", std::string()),
                                  StringList(role.value("tools", json::array())),
                                  LimitValue(role, "priority", kLowestRolePriority),
                                  LimitValue(role, "agents", 0)});
    }
  }
  const auto policies = section.value("policies", json::object());
  config.external_rules = AllowRules(policies.value("external", json::object()));
  config.dangerous_rules = AllowRules(policies.value("dangerous", json::object()));
  for (const auto& room : section.value("rooms", json::array())) {
    if (room.is_object()) {
      config.rooms.push_back(
          Room{room.value("name", std::string()), StringList(room.value("tools", json::array()))});
    }
  }
  for (const auto& agent : section.value("agents", json::array())) {
    if (agent.is_object()) {
      config.agents.push_back(
          AgentEntry{agent.value("role", std::string()), agent.value("text", std::string())});
    }
  }

  const auto reflection = section.value("reflection", json::object());
  auto& r = config.reflection;
  r.enabled = reflection.value("enabled", r.enabled);
  r.knowledge_interval_seconds =
      LimitValue(reflection, "knowledge_interval_seconds", r.knowledge_interval_seconds);
  r.skills_interval_seconds =
      LimitValue(reflection, "skills_interval_seconds", r.skills_interval_seconds);
  const auto has_module = [&](const char* module) {
    return std::find(modules.begin(), modules.end(), module) != modules.end();
  };
  r.knowledge = r.enabled && r.knowledge_interval_seconds > 0 && has_module("knowledge");
  r.skills = r.enabled && r.skills_interval_seconds > 0 && has_module("skills");
  config.tools[OfficeReflectionCatalog::kResultPartTool] =
      OfficeReflectionCatalog::ResultPartTool();
  for (auto& tool : OfficeReflectionCatalog::Tools(r.knowledge, r.skills)) {
    const auto name = tool.name;
    config.tools[name] = std::move(tool);
  }
  for (auto& role : OfficeReflectionCatalog::Roles(r.knowledge, r.skills)) {
    config.roles.push_back(std::move(role));
  }
  return config;
}

std::vector<OfficeConfig::Role> OfficeConfig::CatalogRoles() const {
  std::vector<std::string> read_tools;
  for (const auto& [name, tool] : tools) {
    // The built-in tools belong to the reflection roles.
    if (tool.effect == "read" && !OfficeReflectionCatalog::IsOfficeTool(name)) {
      read_tools.push_back(name);
    }
  }
  std::vector<Role> catalog{
      {"researcher",
       "You find facts and data for the task. Use the read tools when they help. "
       "Give sources and say what is not certain.",
       read_tools},
      {"writer", "You write clear text, code or plans from the task and the given material.", {}},
      {"reviewer",
       "You check the work of other agents against the acceptance criteria. "
       "Give a list of defects and a short verdict.",
       {}},
  };
  for (const auto& role : roles) {
    const auto existing = std::find_if(catalog.begin(), catalog.end(),
                                       [&](const Role& item) { return item.name == role.name; });
    if (existing != catalog.end()) {
      *existing = role;
    } else {
      catalog.push_back(role);
    }
  }
  return catalog;
}

std::string OfficeConfig::RoomOfTool(const std::string& tool) const {
  if (const auto found = tools.find(tool); found != tools.end() && !found->second.room.empty()) {
    return found->second.room;
  }
  for (const auto& room : rooms) {
    if (std::find(room.tools.begin(), room.tools.end(), tool) != room.tools.end()) {
      return "room:" + room.name;
    }
  }
  return "task-board";
}

std::string OfficeConfig::RiskOfTool(const std::string& tool) const {
  const auto found = tools.find(tool);
  return found != tools.end() && found->second.risk == "normal" ? "normal" : "high";
}

OfficeConfig::Limits OfficeConfig::Limits::WithOverrides(const json& overrides) const {
  Limits result = *this;
  if (!overrides.is_object()) {
    return result;
  }
  result.max_active_workers =
      LimitValue(overrides, "max_active_workers", result.max_active_workers);
  result.max_open_goals = LimitValue(overrides, "max_open_goals", result.max_open_goals);
  return result;
}

json OfficeConfig::Limits::ToJson() const {
  return {{"max_agents", max_agents},
          {"max_active_workers", max_active_workers},
          {"goal_token_budget", goal_token_budget},
          {"lease_seconds", lease_seconds},
          {"max_turns", max_turns},
          {"max_messages_per_task", max_messages_per_task},
          {"loop_message_limit", loop_message_limit},
          {"max_tasks_per_goal", max_tasks_per_goal},
          {"max_rounds", max_rounds},
          {"max_output_tokens", max_output_tokens},
          {"goal_max_age_seconds", goal_max_age_seconds},
          {"approval_ttl_seconds", approval_ttl_seconds},
          {"question_ttl_seconds", question_ttl_seconds},
          {"max_open_goals", max_open_goals}};
}

json OfficeConfig::Reflection::ToJson() const {
  return {{"enabled", enabled},
          {"knowledge_interval_seconds", knowledge_interval_seconds},
          {"skills_interval_seconds", skills_interval_seconds},
          {"knowledge", knowledge},
          {"skills", skills}};
}

json OfficeConfig::ToJson() const {
  json tool_items = json::object();
  for (const auto& [name, tool] : tools) {
    tool_items[name] = {{"effect", tool.effect},
                        {"description", tool.description},
                        {"parameters", tool.parameters},
                        {"risk", tool.risk},
                        {"room", RoomOfTool(name)}};
  }
  json room_items = json::array();
  for (const auto& room : rooms) {
    room_items.push_back({{"name", room.name}, {"tools", room.tools}});
  }
  json agent_items = json::array();
  for (const auto& agent : agents) {
    agent_items.push_back({{"role", agent.role}, {"text", agent.text}});
  }
  return {{"orchestrator_prompt", orchestrator_prompt},
          {"limits", limits.ToJson()},
          {"tools", tool_items},
          {"policies",
           {{"external", {{"allow", AllowRulesJson(external_rules)}}},
            {"dangerous", {{"allow", AllowRulesJson(dangerous_rules)}}}}},
          {"rooms", room_items},
          {"agents", agent_items},
          {"modules", modules},
          {"reflection", reflection.ToJson()}};
}

}  // namespace naim::office
