#include "naim/runtime/office/office_agent_runner.h"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <set>
#include <thread>

#include "naim/runtime/office/office_agent_profiler.h"
#include "naim/runtime/office/office_reflection_catalog.h"
#include "naim/runtime/office/office_text.h"
#include "naim/runtime/office/office_turn_time.h"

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
  auto names = role_tools.is_array() ? role_tools : json::array();
  if (std::find(names.begin(), names.end(), OfficeReflectionCatalog::kResultPartTool) ==
      names.end()) {
    names.push_back(OfficeReflectionCatalog::kResultPartTool);
  }
  for (const auto& name : names) {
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

json OfficeAgentRunner::ActionResults(const json& actions) {
  json shown = json::array();
  shown.get_ref<json::array_t&>().resize(actions.size());
  std::size_t remaining = kActionResultsChars;
  bool first = true;
  for (std::size_t index = actions.size(); index-- > 0;) {
    const auto& action = actions.at(index);
    auto result = action.value("result", json());
    const auto text = result.is_string() ? result.get<std::string>() : result.dump();
    const auto limit = std::min(remaining, first ? kNewestResultChars : remaining);
    first = false;
    json entry{{"id", action.at("id")},
               {"tool", action.at("tool")},
               {"arguments", action.at("arguments")},
               {"state", action.at("state")},
               {"reason", action.at("reason")}};
    const bool part = action.at("tool") == OfficeReflectionCatalog::kResultPartTool &&
                      result.is_object() && result.contains("text");
    if (text.size() <= limit) {
      entry["result"] = result;
      remaining -= text.size();
    } else if (part) {
      // A part that the agent read is not cut again and is not offered for
      // a new read: the agent keeps its notes in its turns. The newest part
      // gives the next offset.
      result["text"] = kOldPartText;
      result.erase("next_offset");
      remaining -= std::min(remaining, result.dump().size());
      entry["result"] = std::move(result);
    } else if (limit < kMinResultChars) {
      entry["result"] = "The result is omitted: it is old. Read it with naim_result_part.";
      entry["result_chars"] = text.size();
      entry["next_offset"] = 0;
    } else {
      const auto part = naim::knowledge::ContextUtf8Prefix(text, limit);
      entry["result"] = part;
      entry["result_chars"] = text.size();
      entry["next_offset"] = part.size();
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
      "- A long result shows only its first part: `result_chars` is its size and `next_offset` "
      "the start of the next part. Read the next part with the tool naim_result_part, one part "
      "in each turn. Write what you find in each part in `thought`: the text of an older part "
      "is not shown again. Do not read a part again and do not run the action again to see "
      "its result.\n"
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
      Clip(ActionResults(actions).dump(), kActionResultsChars + 4000) +
      "\nYour previous turns: " + RecentTurns(history).dump() +
      "\nTurn " + std::to_string(task.value("turns", 0) + 1) + " of " +
      std::to_string(config_.limits.max_turns) + ". Give your next turn as one JSON object." +
      "\n" + OfficeTurnTime::Line();
  return json::array({{{"role", "system"}, {"content", system}},
                      {{"role", "user"}, {"content", user}}});
}

bool OfficeAgentRunner::WaitForOfficeActions(const std::string& task_id) const {
  const auto until = OfficeStore::NowMs() + kOfficeActionWaitMs;
  while (store_.HasOpenActions(task_id)) {
    if (OfficeStore::NowMs() >= until) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(kOfficeActionPollMs));
  }
  return true;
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
    // An agent of a reflection role works in the room of its module for all
    // the task, so the views show where it works.
    const auto work_room = OfficeReflectionCatalog::WorkRoom(role->value("name", std::string()));
    const bool module_room = work_room != "infer";
    store_.SetAgentRoom(agent_id, work_room);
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
    if (!module_room) {
      store_.SetAgentRoom(agent_id, "task-board");
    }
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
    bool office_only = true;
    int parts = 0;
    count = 0;
    for (const auto& action : turn.value("actions", json::array())) {
      if (!action.is_object() || ++count > kMaxActionsPerTurn) {
        continue;
      }
      const auto tool = AsText(action.value("tool", json()));
      const auto arguments = action.value("arguments", json::object());
      auto decision = policy_.Decide(role->value("tools", json::array()), tool, arguments);
      // The prompt keeps the newest part in full only when the agent reads
      // one part in each turn.
      if (tool == OfficeReflectionCatalog::kResultPartTool && decision.state != "refused" &&
          ++parts > 1) {
        decision.state = "refused";
        decision.reason = kExtraPartReason;
      }
      const auto record = store_.CreateAction(*task, agent_id, tool, decision.effect, arguments,
                                              decision.state, decision.reason, decision.policy);
      if (record.is_null()) {
        // The agent left the office during the model call; its lease is lost.
        return;
      }
      if (decision.state != "refused") {
        waits_for_action = true;
        office_only = office_only && OfficeReflectionCatalog::IsOfficeTool(tool);
        if (!module_room) {
          store_.SetAgentRoom(agent_id, config_.RoomOfTool(tool));
        }
      }
      taken.push_back({{"id", record.at("id")},
                       {"tool", tool},
                       {"state", decision.state},
                       {"reason", decision.reason}});
    }

    const auto status = turn.value("status", std::string("continue"));
    const json record{{"thought", Clip(AsText(turn.value("thought", json())), 600)},
                      {"messages", sent},
                      {"actions", taken},
                      {"status", status}};
    // A turn that only reads parts of results does not use the turn budget.
    // The office refuses the extra parts of a turn; the first part is read.
    const bool part_read =
        parts > 0 && sent.empty() && status == "continue" &&
        std::all_of(taken.begin(), taken.end(), [](const json& item) {
          return item.at("tool") == OfficeReflectionCatalog::kResultPartTool &&
                 (item.at("state") == "approved" ||
                  item.at("reason") == kExtraPartReason);
        });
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
    // The agent keeps the task and its room while the office runs its own
    // actions; then the views do not show a pause after each turn.
    if (waits_for_action && office_only &&
        store_.RenewLease(task_id, lease_id, lease_seconds) && WaitForOfficeActions(task_id)) {
      continue;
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
