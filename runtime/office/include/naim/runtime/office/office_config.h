#pragma once

#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace naim::office {

// The `office` section of the plane desired state, as the office service
// reads it. The controller validator has checked the section.
class OfficeConfig final {
 public:
  struct Limits {
    int max_agents = 8;
    int max_active_workers = 4;
    int goal_token_budget = 200000;
    int lease_seconds = 300;
    int max_turns = 8;
    int max_messages_per_task = 40;
    int loop_message_limit = 8;
    int max_tasks_per_goal = 8;
    int max_rounds = 2;
    // A reasoning model uses part of it before the JSON answer.
    int max_output_tokens = 4096;
    int max_message_chars = 4000;
    // The office cancels an open goal older than this. 0: no limit. A
    // client that stops waiting for its goals sets it, so that the agents
    // do not work on goals that nobody reads.
    int goal_max_age_seconds = 0;
    // A pending approval or question of the user older than this ends with a
    // typed "no answer" (approval state expired). 0: no limit.
    int approval_ttl_seconds = 86400;
    int question_ttl_seconds = 86400;
    // The office refuses a new goal while this number of goals is open. 0: no
    // limit. Only a runtime override sets it; the desired state has no such
    // limit.
    int max_open_goals = 0;

    // These limits with the runtime overrides of the office store
    // (`max_active_workers`, `max_open_goals`) applied.
    Limits WithOverrides(const nlohmann::json& overrides) const;
    nlohmann::json ToJson() const;
  };
  // 0 is the most important role. A role without a priority has the lowest.
  static constexpr int kLowestRolePriority = 100;
  struct Role {
    std::string name;
    std::string prompt;
    std::vector<std::string> tools;
    // The task board gives ready tasks first to the roles with the lower
    // number, then in the order of their creation.
    int priority = kLowestRolePriority;
    // A fixed number of agents of this role. The office keeps exactly this
    // number: it starts the missing agents, removes the free extra agents and
    // gives tasks of the role only to them. 0: the office starts agents of
    // the role when tasks wait, up to limits.max_agents.
    int agents = 0;
  };
  struct Tool {
    std::string name;
    // read, internal, knowledge_write, external or dangerous.
    std::string effect;
    std::string description;
    nlohmann::json parameters = nlohmann::json::object();
    // high or normal. The operator can sign the approvals of a normal tool
    // as a group; an approval of a high tool needs a rule or its own signature.
    std::string risk = "high";
    // The room of an agent that waits for an action of the tool. Empty: the
    // `office.rooms` room that lists the tool, else the task board.
    std::string room;
  };
  // An `office.policies.external.allow` or `office.policies.dangerous.allow`
  // entry. An action of `tool` matches when each listed argument has one of
  // the listed values.
  struct AllowRule {
    std::string tool;
    std::map<std::string, std::vector<std::string>> arguments;
  };
  struct Room {
    std::string name;
    std::vector<std::string> tools;
  };
  // An `office.agents` entry: the free text of the operator about one agent
  // (name, character, manner of speech, look). The model of the plane
  // interprets it into the agent profile. Without `role` the entry is a
  // universal agent: it takes the tasks of every role that has no fixed
  // agents. With `role` the profile goes to the next agent of that role.
  struct AgentEntry {
    std::string role;
    std::string text;
  };
  static constexpr const char* kUniversalRole = "universal";
  // `office.reflection`: the regular reflection goals of the office. A part
  // runs only when the plane has its module (knowledge, skills). An interval
  // of 0 turns the part off.
  struct Reflection {
    bool enabled = true;
    int knowledge_interval_seconds = 86400;
    int skills_interval_seconds = 86400;
    bool knowledge = false;
    bool skills = false;

    nlohmann::json ToJson() const;
  };

  // `modules` are the NAIM modules of the plane (infer, knowledge, skills,
  // webgateway, voice, interaction); each gets a room. The built-in tools and
  // roles of the reflection parts that run are added to `tools` and `roles`.
  static OfficeConfig FromJson(const nlohmann::json& office,
                               const std::vector<std::string>& modules);

  // The base roles of NAIM and then the configured roles.
  std::vector<Role> CatalogRoles() const;
  // The room of a tool: the `office.rooms` room that lists it, else the task
  // board.
  std::string RoomOfTool(const std::string& tool) const;
  // The risk of the approval of a tool: the `risk` of the tool, high for an
  // unknown tool.
  std::string RiskOfTool(const std::string& tool) const;
  // Settings for the office API and the prompts.
  nlohmann::json ToJson() const;

  std::string orchestrator_prompt;
  Limits limits;
  std::vector<Role> roles;
  std::map<std::string, Tool> tools;
  std::vector<AllowRule> external_rules;
  // A dangerous action that the orchestrator gives to the user and that
  // matches one of these rules is approved without the user.
  std::vector<AllowRule> dangerous_rules;
  std::vector<Room> rooms;
  std::vector<AgentEntry> agents;
  std::vector<std::string> modules;
  Reflection reflection;
};

}  // namespace naim::office
