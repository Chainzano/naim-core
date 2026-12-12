#include "office/office_agent_runner.h"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <set>
#include <thread>
#include <vector>

#include "office/office_agent_profiler.h"
#include "office/office_reflection_catalog.h"
#include "office/office_text.h"

namespace naim::office {

namespace {

using nlohmann::json;

const std::set<std::string> kTerminalGoalStates{"done", "failed", "cancelled"};

std::string AsText(const json& value) {
  if (value.is_string()) {
    return value.get<std::string>();
  }
  return value.is_null() ? std::string() : value.dump();
}

}  // namespace

OfficeAgentRunner::OfficeAgentRunner(OfficeStore& store, OfficeModel& model,
                                     const OfficeConfig& config, const OfficePolicy& policy)
    : store_(store), model_(model), config_(config), policy_(policy) {}

std::string OfficeAgentRunner::ToolList(const json& role_tools) const {
  std::string text;
  for (const auto& name : role_tools) {
    const auto tool = config_.tools.find(AsText(name));
    if (tool == config_.tools.end()) {
      continue;
    }
    text += "- " + tool->first + " (effect " + tool->second.effect + "): " +
            tool->second.description + " Arguments schema: " + tool->second.parameters.dump() +
            "\n";
  }
  return text.empty() ? "You have no tools.\n" : text;
}

json OfficeAgentRunner::ActionResults(const json& actions, const json& read) {
  const auto read_id = read.is_object() ? read.value("action", std::string()) : std::string();
  // The requested part goes first, then the results from the newest to the oldest.
  std::vector<std::size_t> order;
  for (std::size_t index = actions.size(); index-- > 0;) {
    if (actions.at(index).at("id") == read_id) {
      order.insert(order.begin(), index);
    } else {
      order.push_back(index);
    }
  }
  json shown = json::array();
  shown.get_ref<json::array_t&>().resize(actions.size());
  std::size_t remaining = kActionResultsChars;
  bool first = true;
  for (const auto index : order) {
    const auto& action = actions.at(index);
    auto result = action.value("result", json());
    const auto text = result.is_string() ? result.get<std::string>() : result.dump();
    std::size_t offset = 0;
    if (action.at("id") == read_id) {
      offset = std::min<std::size_t>(read.value("offset", std::size_t{0}), text.size());
      // A part starts at the first byte of a character.
      while (offset < text.size() && (static_cast<unsigned char>(text[offset]) & 0xC0) == 0x80) {
        ++offset;
      }
    }
    const auto limit = std::min(remaining, first ? kNewestResultChars : remaining);
    first = false;
    json entry{{"id", action.at("id")},
               {"tool", action.at("tool")},
               {"arguments", action.at("arguments")},
               {"state", action.at("state")},
               {"reason", action.at("reason")}};
    if (offset == 0 && text.size() <= limit) {
      entry["result"] = result;
      remaining -= text.size();
    } else if (limit < kMinResultChars) {
      entry["result"] = "The result is omitted: it is old. Read it with \"read\".";
      entry["result_chars"] = text.size();
      entry["next_offset"] = 0;
    } else {
      const auto part = naim::knowledge::ContextUtf8Prefix(text.substr(offset), limit);
      entry["result"] = part;
      entry["result_chars"] = text.size();
      entry["offset"] = offset;
      if (offset + part.size() < text.size()) {
        entry["next_offset"] = offset + part.size();
      }
      remaining -= part.size();
    }
    shown[index] = std::move(entry);
  }
  return shown;
}

json OfficeAgentRunner::RecentTurns(const json& history) {
  json turns = json::array();
  std::size_t size = 2;
  for (auto turn = history.rbegin(); turn != history.rend(); ++turn) {
    size += turn->dump().size() + 1;
    if (size > kHistoryChars) {
      break;
    }
    turns.push_back(*turn);
  }
  std::reverse(turns.begin(), turns.end());
  return turns;
}

json OfficeAgentRunner::PartRequest(const json& turn, const json& actions) {
  const auto read = turn.value("read", json());
  if (!read.is_object() || !read.contains("action") || !read.at("action").is_string()) {
    return nullptr;
  }
  const auto offset = read.value("offset", json(0));
  if (!offset.is_number_integer() || offset.get<long long>() < 0) {
    return nullptr;
  }
  for (const auto& action : actions) {
    if (action.at("id") == read.at("action")) {
      return {{"action", read.at("action")}, {"offset", offset.get<std::size_t>()}};
    }
  }
  return nullptr;
}

json OfficeAgentRunner::BuildMessages(const json& task, const json& agent, const json& role,
                                      const json& goal, const json& mailbox,
                                      const json& actions) const {
  const auto agent_id = agent.at("id").get<std::string>();
  std::string colleagues;
  for (const auto& other : store_.Agents()) {
    if (other.at("id") != agent_id && colleagues.size() < 2000) {
      const auto name = OfficeAgentProfiler::Name(other);
      colleagues += "- " + other.at("id").get<std::string>() +
                    (name.empty() ? std::string() : " " + name) + " (role " +
                    other.at("role").get<std::string>() + ", " +
                    other.at("state").get<std::string>() + ")\n";
    }
  }
  const auto persona = OfficeAgentProfiler::Persona(agent);
  const std::string system =
      "You are agent " + agent_id + " in the agent office of a NAIM plane. Your role: " +
      role.value("name", std::string()) + ". " + role.value("prompt", std::string()) +
      (persona.empty() ? std::string() : "\n\n" + persona) +
      "\n\nYou work on one task. Each turn, answer with one JSON object and no other text:\n"
      R"({"thought": "short note for the log", )"
      R"("messages": [{"to": "orchestrator or an agent id", "kind": "question or note or handoff", "text": "..."}], )"
      R"("actions": [{"tool": "tool name", "arguments": {}}], )"
      R"("status": "continue or done or blocked", )"
      R"("result": "the complete result of the task when status is done", )"
      R"("reason": "the reason when status is blocked"})"
      "\nRules:\n"
      "- You do not speak to the user. Send a question for the user to the orchestrator "
      "(to: \"orchestrator\", kind: \"question\") and wait for the answer.\n"
      "- Send a message to another agent only when it needs the information. Do not repeat "
      "messages.\n"
      "- Use only your tools. The result of an action comes in a later turn.\n"
      "- A long result comes in parts: `result_chars` is its size and `next_offset` the start "
      "of the next part. To read a part, give \"read\": {\"action\": \"action id\", "
      "\"offset\": next_offset} in your turn; the part comes in the next turn.\n"
      "- When the task is complete, give status \"done\" and the complete result in the "
      "language of the goal. Do not stop with a plan when you can give the result.\n"
      "\nYour tools:\n" +
      ToolList(role.value("tools", json::array())) + "\nOther agents:\n" +
      (colleagues.empty() ? std::string("none\n") : colleagues);

  std::string dependencies;
  for (const auto& other : goal.value("tasks", json::array())) {
    for (const auto& dependency : task.value("depends_on", json::array())) {
      if (other.at("id") == dependency) {
        dependencies += "### " + other.at("title").get<std::string>() + "\n" +
                        Clip(AsText(other.value("result", json())), 4000) + "\n";
      }
    }
  }
  const auto history = task.value("history", json::array());
  const auto read = history.empty() ? json() : history.back().value("read", json());
  json mail = json::array();
  for (const auto& message : mailbox) {
    mail.push_back({{"from", message.at("sender")},
                    {"kind", message.at("kind")},
                    {"text", message.at("text")}});
  }
  const std::string user =
      "Goal of the user: " + AsText(goal.value("text", json())) +
      "\n\nYour task: " + AsText(task.value("title", json())) +
      "\nTask details: " + AsText(task.value("goal", json())) +
      "\nAcceptance criteria: " + AsText(task.value("acceptance", json())) +
      "\n\nResults of the tasks that this task needs:\n" +
      (dependencies.empty() ? std::string("none\n") : dependencies) +
      "\nNew messages to you: " + mail.dump() +
      "\nYour actions and their results: " +
      Clip(ActionResults(actions, read).dump(), kActionResultsChars + 4000) +
      "\nYour previous turns: " + RecentTurns(history).dump() +
      "\nTurn " + std::to_string(task.value("turns", 0) + 1) + " of " +
      std::to_string(config_.limits.max_turns) + ". Give your next turn as one JSON object.";
  return json::array({{{"role", "system"}, {"content", system}},
                      {{"role", "user"}, {"content", user}}});
}

void OfficeAgentRunner::Run(const OfficeLease& lease) {
  const auto task_id = lease.task.at("id").get<std::string>();
  const auto goal_id = lease.task.at("goal_id").get<std::string>();
  const auto agent_id = lease.agent.at("id").get<std::string>();
  const auto& lease_id = lease.lease_id;
  const auto lease_seconds = config_.limits.lease_seconds;
  const auto role = store_.Role(lease.task.at("role").get<std::string>());
  if (!role) {
    store_.FinishLease(task_id, lease_id, "failed", "The role of the task is not available.");
    return;
  }
  for (;;) {
    if (!store_.RenewLease(task_id, lease_id, lease_seconds)) {
      return;
    }
    const auto task = store_.Task(task_id);
    const auto goal = store_.Goal(goal_id);
    if (!task || !goal || kTerminalGoalStates.contains(goal->at("state").get<std::string>())) {
      store_.FinishLease(task_id, lease_id, "cancelled", "The goal ended.");
      return;
    }
    if (task->value("turns", 0) >= config_.limits.max_turns) {
      store_.FinishLease(task_id, lease_id, "failed",
                         "The agent used the turn budget of the task. Last turns: " +
                             Clip(task->value("history", json::array()).dump(), 2000));
      return;
    }
    const auto mailbox = store_.TakeMailbox(agent_id);
    const auto messages =
        BuildMessages(*task, lease.agent, *role, *goal, mailbox, store_.TaskActions(task_id));
    // An agent of a reflection role works in the room of its module, so the
    // views show where it works.
    store_.SetAgentRoom(agent_id,
                        OfficeReflectionCatalog::WorkRoom(role->value("name", std::string())));
    OfficeModelReply reply;
    try {
      reply = model_.Complete(messages, "background", config_.limits.max_output_tokens,
                              OfficeModel::JsonObject());
    } catch (const std::exception& error) {
      std::cerr << "[naim-office] agent " << agent_id << " model call failed: " << error.what()
                << "\n";
      store_.RecordTurn(task_id, lease_id, {{"error", Clip(error.what(), 400)}});
      store_.SetAgentRoom(agent_id, "task-board");
      // A short pause, so a failing model is not called in a tight loop.
      std::this_thread::sleep_for(std::chrono::seconds(5));
      continue;
    }
    store_.AddAgentTokens(agent_id, reply.tokens);
    if (!store_.AddGoalTokens(goal_id, reply.tokens, config_.limits.goal_token_budget)) {
      return;
    }
    store_.SetAgentRoom(agent_id, "task-board");
    const auto& turn = reply.object;
    if (!turn.is_object()) {
      store_.RecordTurn(task_id, lease_id,
                        {{"error", "The answer was not one JSON object. Answer only with JSON."},
                         {"text", Clip(reply.text, 600)}});
      continue;
    }

    // The lease can end during the model call: the agent left the office or
    // the lease expired. Then the turn writes no messages and no actions.
    if (!store_.HoldsLease(task_id, lease_id)) {
      return;
    }
    json sent = json::array();
    bool asked = false;
    int count = 0;
    for (const auto& message : turn.value("messages", json::array())) {
      if (!message.is_object() || ++count > kMaxMessagesPerTurn) {
        continue;
      }
      auto recipient = AsText(message.value("to", json()));
      if (recipient == "user") {
        recipient = "orchestrator";
      }
      const auto kind = message.value("kind", std::string("note"));
      const auto text = AsText(message.value("text", json()));
      if (recipient.empty() || text.empty()) {
        continue;
      }
      const auto delivered =
          store_.PostMessage(goal_id, task_id, agent_id, recipient, kind, text, config_.limits);
      asked = asked || (delivered.delivered && recipient == "orchestrator" && kind == "question");
      sent.push_back({{"to", recipient},
                      {"kind", kind},
                      {"text", Clip(text, 300)},
                      {"delivered", delivered.delivered},
                      {"reason", delivered.reason}});
    }

    json taken = json::array();
    bool waits_for_action = false;
    count = 0;
    for (const auto& action : turn.value("actions", json::array())) {
      if (!action.is_object() || ++count > kMaxActionsPerTurn) {
        continue;
      }
      const auto tool = AsText(action.value("tool", json()));
      const auto arguments = action.value("arguments", json::object());
      const auto decision = policy_.Decide(role->value("tools", json::array()), tool, arguments);
      const auto record = store_.CreateAction(*task, agent_id, tool, decision.effect, arguments,
                                              decision.state, decision.reason, decision.policy);
      if (record.is_null()) {
        // The agent left the office during the model call; its lease is lost.
        return;
      }
      if (decision.state != "refused") {
        waits_for_action = true;
        store_.SetAgentRoom(agent_id, config_.RoomOfTool(tool));
      }
      taken.push_back({{"id", record.at("id")},
                       {"tool", tool},
                       {"state", decision.state},
                       {"reason", decision.reason}});
    }

    const auto status = turn.value("status", std::string("continue"));
    json record{{"thought", Clip(AsText(turn.value("thought", json())), 600)},
                {"messages", sent},
                {"actions", taken},
                {"status", status}};
    const auto read = PartRequest(turn, store_.TaskActions(task_id));
    if (!read.is_null()) {
      record["read"] = read;
    }
    const bool part_read =
        !read.is_null() && sent.empty() && taken.empty() && status == "continue";
    if (!store_.RecordTurn(task_id, lease_id, record, part_read)) {
      return;
    }
    if (status == "done") {
      auto result = AsText(turn.value("result", json()));
      if (result.empty()) {
        result = AsText(turn.value("thought", json()));
      }
      store_.FinishLease(task_id, lease_id, "done", result);
      return;
    }
    if (status == "blocked") {
      store_.FinishLease(task_id, lease_id, "failed",
                         "The agent is blocked: " + AsText(turn.value("reason", json())));
      return;
    }
    if (waits_for_action) {
      store_.FinishLease(task_id, lease_id, "waiting_action");
      store_.RefreshTasks();
      return;
    }
    if (asked) {
      store_.FinishLease(task_id, lease_id, "waiting_answer");
      return;
    }
  }
}

}  // namespace naim::office
