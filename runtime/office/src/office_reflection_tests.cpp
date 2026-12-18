#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "naim/runtime/office/office_agent_runner.h"
#include "naim/runtime/office/office_config.h"
#include "naim/runtime/office/office_database.h"
#include "naim/runtime/office/office_policy.h"
#include "naim/runtime/office/office_reflection.h"
#include "naim/runtime/office/office_reflection_catalog.h"
#include "naim/runtime/office/office_reflection_executor.h"
#include "naim/runtime/office/office_reflection_tools.h"
#include "naim/runtime/office/office_store.h"

namespace {

using nlohmann::json;
using naim::office::OfficeConfig;
using naim::office::OfficeDatabase;
using naim::office::OfficeModelReply;
using naim::office::OfficeReflectionCatalog;
using naim::office::OfficeReflectionExecutor;
using naim::office::OfficeStore;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("office_reflection_tests: " + message);
  }
}

std::filesystem::path TempDb(const std::string& name) {
  const auto path = std::filesystem::temp_directory_path() /
                    ("naim-office-reflection-" + name + "-" +
                     std::to_string(std::random_device{}()) + ".sqlite");
  std::filesystem::remove(path);
  return path;
}

OfficeConfig ReflectionConfig(const json& reflection = json::object()) {
  return OfficeConfig::FromJson(
      json{{"tools", {{"device_action", {{"effect", "external"}, {"description", "switch"}}}}},
           {"policies",
            {{"external", {{"allow", json::array({{{"tool", "device_action"}}})}}}}},
           {"roles", json::array({{{"name", "operator"},
                                   {"prompt", "You switch devices."},
                                   {"tools", {"device_action"}}}})},
           {"reflection", reflection}},
      {"infer", "knowledge", "skills"});
}

// Reflection tools that answer from a script and keep the calls.
class ScriptedTools final : public naim::office::OfficeReflectionTools {
 public:
  json Run(const std::string& tool, const json& arguments) override {
    calls.emplace_back(tool, arguments);
    if (answers.empty()) {
      throw std::runtime_error("no answer for " + tool);
    }
    auto answer = answers.front();
    answers.erase(answers.begin());
    if (answer.is_string()) {
      throw std::runtime_error(answer.get<std::string>());
    }
    return answer;
  }

  std::vector<json> answers;
  std::vector<std::pair<std::string, json>> calls;
};

// The model of a reflection agent: it keeps the room of the agent during the
// call and ends the task.
class RoomModel final : public naim::office::OfficeModel {
 public:
  explicit RoomModel(OfficeStore& store) : store_(store) {}
  OfficeModelReply Complete(const json& messages, const std::string&, int,
                            const json&) override {
    system = messages.at(0).at("content").get<std::string>();
    for (const auto& agent : store_.Agents()) {
      if (agent.at("state") == "working") {
        room = agent.at("room").get<std::string>();
      }
    }
    const json answer{{"status", "done"}, {"result", "The vault is in order."}};
    return OfficeModelReply{answer, answer.dump(), 10};
  }

  std::string system;
  std::string room;

 private:
  OfficeStore& store_;
};

// The built-in tools and roles come with the modules of the plane and the
// `office.reflection` settings.
void CatalogFollowsModules() {
  const auto config = ReflectionConfig();
  Expect(config.reflection.knowledge && config.reflection.skills,
         "reflection is not on by default");
  Expect(config.tools.contains("naim_knowledge_scan") && config.tools.contains("naim_skill_fix") &&
             !config.tools.contains("naim_skill_job"),
         "the built-in tools are wrong");
  Expect(config.RoomOfTool("naim_knowledge_link") == "knowledge" &&
             config.RoomOfTool("naim_skill_inspect") == "skills" &&
             config.RoomOfTool("device_action") == "task-board",
         "the built-in tools are not in their module rooms");
  Expect(config.tools.at("naim_knowledge_link").effect == "knowledge_write" &&
             config.tools.at("naim_skill_fix").effect == "internal",
         "a built-in tool needs an approval");
  const auto roles = config.CatalogRoles();
  const auto has_role = [&](const std::string& name) {
    return std::any_of(roles.begin(), roles.end(),
                       [&](const OfficeConfig::Role& role) { return role.name == name; });
  };
  Expect(has_role("knowledge-curator") && has_role("skill-auditor") && has_role("operator"),
         "the reflection roles are not in the catalog");
  Expect(config.ToJson().at("reflection").at("knowledge") == true,
         "the office settings do not show the reflection");

  const auto off = ReflectionConfig({{"enabled", false}});
  Expect(!off.reflection.knowledge && !off.tools.contains("naim_knowledge_scan") &&
             !off.tools.contains("naim_skill_list"),
         "reflection off still adds the built-in tools");
  const auto no_skills = ReflectionConfig({{"skills_interval_seconds", 0}});
  Expect(no_skills.reflection.knowledge && !no_skills.reflection.skills &&
             !no_skills.tools.contains("naim_skill_list"),
         "an interval of 0 does not turn the part off");
  const auto plain = OfficeConfig::FromJson(json::object(), {"infer"});
  // Each office has only the tool that reads parts of long results.
  Expect(!plain.reflection.knowledge && !plain.reflection.skills && plain.tools.size() == 1 &&
             plain.tools.contains(OfficeReflectionCatalog::kResultPartTool),
         "a plane without the modules got reflection tools");
  Expect(OfficeReflectionCatalog::WorkRoom("knowledge-curator") == "knowledge" &&
             OfficeReflectionCatalog::WorkRoom("researcher") == "infer",
         "the work rooms are wrong");
}

// The office keeps its built-in actions: the applications do not get them in
// the approved list and cannot complete them; the executor runs them.
void OfficeActionsStayInTheOffice() {
  const auto path = TempDb("actions");
  const auto config = ReflectionConfig();
  OfficeStore store(path);
  store.SyncRoles(config.CatalogRoles());
  store.CreateGoal(
      "Reflection", OfficeReflectionCatalog::kKnowledgeOrigin, nullptr,
      json::array({{{"key", "curate"}, {"title", "Curate"}, {"goal", "curate"},
                    {"role", "knowledge-curator"}},
                   {{"key", "light"}, {"title", "Light"}, {"goal", "switch"},
                    {"role", "operator"}}}));
  const auto lease = store.LeaseNextTask(4, 30);
  Expect(lease.has_value(), "no task was leased");
  const auto agent = lease->agent.at("id").get<std::string>();
  const auto scan = store.CreateAction(lease->task, agent, "naim_knowledge_scan", "read",
                                       json::object(), "approved", "", "automatic read");
  const auto app = store.CreateAction(lease->task, agent, "device_action", "external",
                                      {{"device", "lamp"}}, "approved", "", "rule");
  Expect(scan.at("executor") == "office" && app.at("executor") == "app",
         "the executor of the actions is wrong");
  const auto approved = store.Actions("approved", 100);
  Expect(approved.size() == 1 && approved.at(0).at("id") == app.at("id"),
         "an application gets an office action: " + approved.dump());
  Expect(store.Actions("", 100).size() == 2, "the full action list lost an office action");
  Expect(!store.CompleteAction(scan.at("id").get<std::string>(), true, json::object(), "app"),
         "an application completed an office action");
  Expect(!store.CompleteAction(app.at("id").get<std::string>(), true, json::object(), "office"),
         "the office completed an application action");

  ScriptedTools tools;
  OfficeReflectionExecutor executor(store, tools);
  // The first scan starts at the first record and keeps the cursor.
  tools.answers.push_back({{"items", json::array({{{"block_id", "b-3"}}})},
                           {"without_relations", 1},
                           {"next", "heads:b-7"},
                           {"done", false}});
  auto next = store.NextOfficeAction();
  Expect(next && next->at("id") == scan.at("id"), "the executor did not get the scan");
  executor.Run(*next);
  Expect(tools.calls.at(0).first == "naim_knowledge_scan" &&
             !tools.calls.at(0).second.contains("after"),
         "the first scan did not start at the first record");
  Expect(store.Action(scan.at("id").get<std::string>())->at("state") == "done" &&
             store.MetaValue(OfficeReflectionExecutor::kScanCursorKey) == "heads:b-7",
         "the scan did not end or lost its cursor");
  // The next scan continues at the cursor; at the end the cursor goes back.
  store.CreateAction(lease->task, agent, "naim_knowledge_scan", "read", json::object(),
                     "approved", "", "automatic read");
  tools.answers.push_back({{"items", json::array()}, {"next", ""}, {"done", true}});
  executor.Run(*store.NextOfficeAction());
  Expect(tools.calls.at(1).second.value("after", std::string()) == "heads:b-7",
         "the scan did not continue at the cursor");
  Expect(store.MetaValue(OfficeReflectionExecutor::kScanCursorKey).empty(),
         "the cursor did not go back after the end of the vault");
  // Pages without records to change cost no turn: one scan reads on to the
  // first page with a record without relations or catalog hints.
  const auto pages = store.CreateAction(lease->task, agent, "naim_knowledge_scan", "read",
                                        json::object(), "approved", "", "automatic read");
  tools.answers.push_back({{"items", json::array()}, {"next", "heads:c-1"}, {"done", false}});
  tools.answers.push_back({{"items", json::array({{{"block_id", "c-2"}}})},
                           {"without_relations", 0},
                           {"without_catalog", 0},
                           {"next", "heads:c-2"},
                           {"done", false}});
  tools.answers.push_back({{"items", json::array({{{"block_id", "c-3"}}})},
                           {"without_catalog", 1},
                           {"next", "heads:c-3"},
                           {"done", false}});
  executor.Run(*store.NextOfficeAction());
  Expect(tools.calls.size() == 5 && tools.calls.at(3).second.at("after") == "heads:c-1" &&
             tools.calls.at(4).second.at("after") == "heads:c-2",
         "the scan did not read on to the page with records to change");
  Expect(store.Action(pages.at("id").get<std::string>())->at("result").at("items").size() == 1 &&
             store.MetaValue(OfficeReflectionExecutor::kScanCursorKey) == "heads:c-3",
         "the scan lost the records to change or the cursor of the last page");

  // A failed tool fails the action with the reason.
  tools.calls.clear();
  const auto read = store.CreateAction(lease->task, agent, "naim_knowledge_read", "read",
                                       {{"block_id", "b-1"}}, "approved", "", "automatic read");
  tools.answers.push_back("HTTP 400: the record is not visible to this plane");
  executor.Run(*store.NextOfficeAction());
  const auto failed = store.Action(read.at("id").get<std::string>());
  Expect(failed->at("state") == "failed" &&
             failed->at("result").at("error").get<std::string>().find("not visible") !=
                 std::string::npos,
         "a failed tool did not fail the action: " + failed->dump());
  // A refusal of the tool (ok false) fails the action and keeps the reason.
  const auto missing = store.CreateAction(lease->task, agent, "naim_knowledge_read", "read",
                                          {{"block_id", "b-9"}}, "approved", "", "automatic read");
  tools.answers.push_back({{"ok", false}, {"error", "not_found"}, {"message", "no block b-9"}});
  executor.Run(*store.NextOfficeAction());
  const auto refused = store.Action(missing.at("id").get<std::string>());
  Expect(refused->at("state") == "failed" && refused->at("result").at("error") == "not_found",
         "a refusal of the tool did not fail the action: " + refused->dump());
  Expect(!store.NextOfficeAction().has_value(), "an ended office action is still due");
  std::filesystem::remove(path);
}

// A skill fix starts a job and waits for it without a hold on the executor.
void SkillFixWaitsForTheJob() {
  const auto path = TempDb("skill-fix");
  const auto config = ReflectionConfig();
  OfficeStore store(path);
  store.SyncRoles(config.CatalogRoles());
  store.CreateGoal("Reflection", OfficeReflectionCatalog::kSkillsOrigin, nullptr,
                   json::array({{{"key", "audit"}, {"title", "Audit"}, {"goal", "audit"},
                                 {"role", "skill-auditor"}}}));
  const auto lease = store.LeaseNextTask(4, 30);
  const auto agent = lease->agent.at("id").get<std::string>();
  const auto fix = store.CreateAction(
      lease->task, agent, "naim_skill_fix", "internal",
      {{"skill_id", "s-1"}, {"findings", "it fails"}, {"change", "fix it"}}, "approved", "",
      "automatic internal");
  const auto id = fix.at("id").get<std::string>();
  ScriptedTools tools;
  OfficeReflectionExecutor executor(store, tools);
  tools.answers.push_back({{"ok", true}, {"job_id", "job-1"}, {"status", "queued"}});
  executor.Run(*store.NextOfficeAction());
  Expect(store.Action(id)->at("state") == "approved" &&
             store.Action(id)->at("executor_state").at("job_id") == "job-1",
         "the fix did not keep its job");
  Expect(!store.NextOfficeAction().has_value(), "the fix job is asked again at once");

  // The job is still open; then it ends approved.
  tools.answers.push_back({{"done", false}, {"job", {{"status", "running"}}}});
  tools.answers.push_back("HTTP 502: controller restart");
  tools.answers.push_back({{"done", true}, {"job", {{"id", "job-1"}, {"status", "approved"}}}});
  for (int step = 0; step < 3; ++step) {
    executor.Run(*store.Action(id));
  }
  Expect(tools.calls.size() == 4 && tools.calls.at(1).first == "naim_skill_job" &&
             tools.calls.at(1).second.at("job_id") == "job-1",
         "the executor did not ask for the job");
  const auto done = store.Action(id);
  Expect(done->at("state") == "done" && done->at("result").at("status") == "approved",
         "the approved job did not complete the fix: " + done->dump());

  // A rejected job fails the fix.
  const auto rejected = store.CreateAction(
      lease->task, agent, "naim_skill_fix", "internal",
      {{"skill_id", "s-2"}, {"findings", "x"}, {"change", "y"}}, "approved", "", "");
  tools.answers.push_back({{"ok", true}, {"job_id", "job-2"}, {"status", "queued"}});
  tools.answers.push_back({{"done", true}, {"job", {{"id", "job-2"}, {"status", "rejected"}}}});
  executor.Run(*store.NextOfficeAction());
  executor.Run(*store.Action(rejected.at("id").get<std::string>()));
  Expect(store.Action(rejected.at("id").get<std::string>())->at("state") == "failed",
         "a rejected job did not fail the fix");

  // A fix that the controller does not allow fails at once with the reason.
  const auto refused = store.CreateAction(
      lease->task, agent, "naim_skill_fix", "internal",
      {{"skill_id", "seed"}, {"findings", "x"}, {"change", "y"}}, "approved", "", "");
  tools.answers.push_back(
      {{"ok", false}, {"error", "not_allowed"}, {"message", "an operator skill"}});
  executor.Run(*store.NextOfficeAction());
  const auto refused_state = store.Action(refused.at("id").get<std::string>());
  Expect(refused_state->at("state") == "failed" &&
             refused_state->at("result").at("message") == "an operator skill",
         "a refused fix lost its reason: " + refused_state->dump());

  // A job that the controller does not know fails the fix at once.
  const auto lost = store.CreateAction(
      lease->task, agent, "naim_skill_fix", "internal",
      {{"skill_id", "s-3"}, {"findings", "x"}, {"change", "y"}}, "approved", "", "");
  const auto lost_id = lost.at("id").get<std::string>();
  tools.answers.push_back({{"ok", true}, {"job_id", "job-3"}, {"status", "queued"}});
  tools.answers.push_back({{"ok", false}, {"error", "not_found"}, {"message", "no job job-3"}});
  executor.Run(*store.NextOfficeAction());
  executor.Run(*store.Action(lost_id));
  Expect(store.Action(lost_id)->at("state") == "failed" &&
             store.Action(lost_id)->at("result").at("error") == "not_found",
         "an unknown job did not fail the fix: " + store.Action(lost_id)->dump());

  // Job state requests that fail again and again end the fix.
  const auto silent = store.CreateAction(
      lease->task, agent, "naim_skill_fix", "internal",
      {{"skill_id", "s-4"}, {"findings", "x"}, {"change", "y"}}, "approved", "", "");
  const auto silent_id = silent.at("id").get<std::string>();
  tools.answers.push_back({{"ok", true}, {"job_id", "job-4"}, {"status", "queued"}});
  executor.Run(*store.NextOfficeAction());
  for (int step = 0; step < OfficeReflectionExecutor::kMaxPollErrors; ++step) {
    Expect(store.Action(silent_id)->at("state") == "approved",
           "the fix ended before the error limit");
    tools.answers.push_back("HTTP 401: the office is not known");
    executor.Run(*store.Action(silent_id));
  }
  Expect(store.Action(silent_id)->at("state") == "failed",
         "a job without a state did not fail the fix");
  std::filesystem::remove(path);
}

// The regular goals: the first after a delay, one open goal of a part, the
// interval, and an own age limit.
void RegularGoals() {
  const auto path = TempDb("goals");
  const auto config = ReflectionConfig();
  OfficeStore store(path);
  store.SyncRoles(config.CatalogRoles());
  naim::office::OfficeReflection reflection(store, config);
  Expect(reflection.Tick() == 0, "a goal came before the first delay");

  // A cancelled knowledge goal of two days ago: a new knowledge goal is due.
  const auto old = store.CreateGoal("old", OfficeReflectionCatalog::kKnowledgeOrigin)
                       .at("id")
                       .get<std::string>();
  store.CancelGoal(old);
  const auto age = [&](const std::string& id, std::int64_t ms) {
    OfficeDatabase db(path);
    db.Exec("UPDATE goals SET created_at = created_at - ? WHERE id = ?", {ms, id});
  };
  age(old, 2LL * 24 * 60 * 60 * 1000);
  Expect(reflection.Tick() == 1, "the due knowledge goal did not come");
  const auto goal = store.LastGoalOfOrigin(OfficeReflectionCatalog::kKnowledgeOrigin);
  Expect(goal && goal->at("id") != old, "the new knowledge goal is not the last goal");
  const auto full = store.Goal(goal->at("id").get<std::string>());
  Expect(full->at("state") == "running" && full->at("tasks").size() == 1 &&
             full->at("tasks").at(0).at("role") == "knowledge-curator" &&
             full->at("tasks").at(0).at("state") == "ready",
         "the knowledge goal has no ready curator task: " + full->dump());
  Expect(reflection.Tick() == 0, "a second knowledge goal came while one is open");

  // The usual age limit does not cancel reflection goals; their own does.
  age(goal->at("id").get<std::string>(), 3LL * 60 * 60 * 1000);
  Expect(store.CancelOldGoals(1000) == 0, "the usual age limit cancelled a reflection goal");
  Expect(reflection.Tick() == 0 &&
             store.Goal(goal->at("id").get<std::string>())->at("state") == "cancelled",
         "an old reflection goal was not cancelled");
  Expect(reflection.Tick() == 0, "a goal came before the interval");

  // The open goal limit stops the reflection goals too.
  const auto limited = ReflectionConfig();
  store.SetLimitOverrides({{"max_open_goals", 1}});
  store.CreateGoal("user goal", "api");
  age(goal->at("id").get<std::string>(), 2LL * 24 * 60 * 60 * 1000);
  naim::office::OfficeReflection limited_reflection(store, limited);
  Expect(limited_reflection.Tick() == 0, "a reflection goal passed the open goal limit");
  std::filesystem::remove(path);
}

// An agent of a reflection role calls the model from the room of its module.
void AgentWorksInTheModuleRoom() {
  const auto path = TempDb("room");
  const auto config = ReflectionConfig();
  OfficeStore store(path);
  store.SyncRoles(config.CatalogRoles());
  store.CreateGoal("Reflection", OfficeReflectionCatalog::kKnowledgeOrigin, nullptr,
                   json::array({{{"key", "curate"}, {"title", "Curate"}, {"goal", "curate"},
                                 {"role", "knowledge-curator"}}}));
  const auto lease = store.LeaseNextTask(4, 30);
  Expect(lease.has_value(), "the curator task was not leased");
  RoomModel model(store);
  const naim::office::OfficePolicy policy(config);
  naim::office::OfficeAgentRunner runner(store, model, config, policy);
  runner.Run(*lease);
  Expect(model.room == "knowledge", "the curator did not work in the knowledge room: " +
                                        model.room);
  Expect(model.system.find("naim_knowledge_link (effect knowledge_write)") != std::string::npos,
         "the curator prompt has no knowledge tools");
  std::filesystem::remove(path);
}

// A model that asks for one office action and then ends the task. It keeps
// the room of the agent at each call.
class OfficeActionModel final : public naim::office::OfficeModel {
 public:
  explicit OfficeActionModel(OfficeStore& store) : store_(store) {}
  OfficeModelReply Complete(const json&, const std::string&, int, const json&) override {
    for (const auto& agent : store_.Agents()) {
      if (agent.at("state") == "working") {
        rooms.push_back(agent.at("room").get<std::string>());
      }
    }
    const json answer =
        rooms.size() == 1
            ? json{{"status", "continue"},
                   {"actions", json::array({{{"tool", "naim_knowledge_scan"},
                                             {"arguments", json::object()}}})}}
            : json{{"status", "done"}, {"result", "The vault is in order."}};
    return OfficeModelReply{answer, answer.dump(), 10};
  }

  std::vector<std::string> rooms;

 private:
  OfficeStore& store_;
};

// While the office runs the action of a reflection agent, the agent keeps
// its task and stays in the room of its module.
void AgentKeepsTaskDuringOfficeActions() {
  const auto path = TempDb("keep-task");
  const auto config = ReflectionConfig();
  OfficeStore store(path);
  store.SyncRoles(config.CatalogRoles());
  store.CreateGoal("Reflection", OfficeReflectionCatalog::kKnowledgeOrigin, nullptr,
                   json::array({{{"key", "curate"}, {"title", "Curate"}, {"goal", "curate"},
                                 {"role", "knowledge-curator"}}}));
  const auto lease = store.LeaseNextTask(4, 30);
  Expect(lease.has_value(), "the curator task was not leased");
  const auto task_id = lease->task.at("id").get<std::string>();
  const auto agent_id = lease->agent.at("id").get<std::string>();
  OfficeActionModel model(store);
  const naim::office::OfficePolicy policy(config);
  naim::office::OfficeAgentRunner runner(store, model, config, policy);
  std::thread work([&] { runner.Run(*lease); });

  std::optional<json> action;
  for (int i = 0; i < 200 && !action; ++i) {
    action = store.NextOfficeAction();
    if (!action) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  }
  bool kept = false;
  if (action) {
    const auto task = store.Task(task_id);
    for (const auto& agent : store.Agents()) {
      kept = kept || (agent.at("id") == agent_id && agent.at("state") == "working" &&
                      agent.at("room") == "knowledge" && task &&
                      task->at("state") == "leased");
    }
    ScriptedTools tools;
    tools.answers.push_back({{"items", json::array()}, {"next", ""}, {"done", true}});
    OfficeReflectionExecutor(store, tools).Run(*action);
  }
  work.join();
  Expect(action.has_value(), "the agent did not ask for the office action");
  Expect(kept, "the agent did not keep its task and room during the office action");
  Expect(store.Task(task_id)->at("state") == "done", "the task did not end");
  Expect(model.rooms == std::vector<std::string>{"knowledge", "knowledge"},
         "the agent left the module room between the turns");
  std::filesystem::remove(path);
}

// A model that reads two parts in one turn and then ends the task.
class TwoPartsModel final : public naim::office::OfficeModel {
 public:
  explicit TwoPartsModel(std::string source) : source_(std::move(source)) {}
  OfficeModelReply Complete(const json&, const std::string&, int, const json&) override {
    const json read = {{"tool", OfficeReflectionCatalog::kResultPartTool},
                       {"arguments", {{"action_id", source_}}}};
    const json answer = ++calls == 1
                            ? json{{"status", "continue"}, {"actions", json::array({read, read})}}
                            : json{{"status", "done"}, {"result", "Read."}};
    return OfficeModelReply{answer, answer.dump(), 10};
  }

  int calls = 0;

 private:
  std::string source_;
};

// An agent reads one part in each turn: the prompt keeps the newest part in
// full only then.
void OnePartInEachTurn() {
  const auto path = TempDb("one-part");
  const auto config = ReflectionConfig();
  OfficeStore store(path);
  store.SyncRoles(config.CatalogRoles());
  store.CreateGoal("Read", "api", nullptr,
                   json::array({{{"key", "read"}, {"title", "Read"}, {"goal", "read"},
                                 {"role", "operator"}}}));
  const auto lease = store.LeaseNextTask(4, 30);
  Expect(lease.has_value(), "the task was not leased");
  const auto task_id = lease->task.at("id").get<std::string>();
  const auto source = store.CreateAction(lease->task, lease->agent.at("id").get<std::string>(),
                                         "device_action", "external", json::object(), "approved",
                                         "", "rule");
  const auto source_id = source.at("id").get<std::string>();
  store.CompleteAction(source_id, true, std::string(20000, 'a'), "app");
  TwoPartsModel model(source_id);
  const naim::office::OfficePolicy policy(config);
  naim::office::OfficeAgentRunner runner(store, model, config, policy);
  std::thread work([&] { runner.Run(*lease); });
  std::optional<json> action;
  for (int i = 0; i < 200 && !action; ++i) {
    action = store.NextOfficeAction();
    if (!action) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  }
  if (action) {
    ScriptedTools tools;
    OfficeReflectionExecutor(store, tools).Run(*action);
  }
  work.join();
  int done = 0;
  int refused = 0;
  for (const auto& item : store.TaskActions(task_id)) {
    if (item.at("tool") != OfficeReflectionCatalog::kResultPartTool) {
      continue;
    }
    done += item.at("state") == "done" ? 1 : 0;
    refused +=
        item.at("state") == "refused" &&
                item.at("reason") == naim::office::OfficeAgentRunner::kExtraPartReason
            ? 1
            : 0;
  }
  Expect(done == 1 && refused == 1, "the second part of a turn was not refused");
  const auto task = store.Task(task_id);
  Expect(task->at("state") == "done", "the task did not end");
  Expect(task->value("part_turns", 0) == 1 && task->value("turns", 0) == 1,
         "the part turn with a refused extra part used the turn budget: " +
             task->dump().substr(0, 300));
  std::filesystem::remove(path);
}

// naim_result_part: each role reads the parts of the long results of its own
// task; the office runs the tool itself.
void ResultPartsOfOwnTask() {
  const auto path = TempDb("result-part");
  const auto config = ReflectionConfig();
  OfficeStore store(path);
  store.SyncRoles(config.CatalogRoles());
  const naim::office::OfficePolicy policy(config);
  const auto decision =
      policy.Decide(json::array(), OfficeReflectionCatalog::kResultPartTool,
                    {{"action_id", "action-1"}});
  Expect(decision.state == "approved" && decision.effect == "read",
         "a role without tools cannot read a result part");
  store.CreateGoal("Two tasks", "api", nullptr,
                   json::array({{{"key", "one"}, {"title", "One"}, {"goal", "one"},
                                 {"role", "operator"}},
                                {{"key", "two"}, {"title", "Two"}, {"goal", "two"},
                                 {"role", "operator"}}}));
  const auto first = store.LeaseNextTask(4, 30);
  const auto second = store.LeaseNextTask(4, 30);
  Expect(first && second, "the tasks were not leased");
  const auto agent = first->agent.at("id").get<std::string>();
  const auto source = store.CreateAction(first->task, agent, "device_action", "external",
                                         json::object(), "approved", "", "rule");
  const auto source_id = source.at("id").get<std::string>();
  const std::string text = std::string(7000, 'a') + "\xC3\xA9" + std::string(5000, 'b');
  store.CompleteAction(source_id, true, text, "app");

  ScriptedTools tools;
  OfficeReflectionExecutor executor(store, tools);
  const auto read = [&](const naim::office::OfficeLease& lease, const json& arguments) {
    const auto made = store.CreateAction(lease.task, lease.agent.at("id").get<std::string>(),
                                         OfficeReflectionCatalog::kResultPartTool, "read",
                                         arguments, "approved", "", "automatic read");
    executor.Run(*store.NextOfficeAction());
    return *store.Action(made.at("id").get<std::string>());
  };
  const auto part = read(*first, {{"action_id", source_id}});
  Expect(part.at("state") == "done" && part.at("result").at("offset") == 0 &&
             part.at("result").at("text").get<std::string>().size() ==
                 OfficeReflectionExecutor::kResultPartChars &&
             part.at("result").at("next_offset") == OfficeReflectionExecutor::kResultPartChars &&
             part.at("result").at("result_chars") == text.size(),
         "the first part is wrong: " + part.dump().substr(0, 300));
  // A part starts at the first byte of a character.
  const auto middle = read(*first, {{"action_id", source_id}, {"offset", 7001}});
  Expect(middle.at("result").at("offset") == 7002 &&
             middle.at("result").at("text").get<std::string>().size() == 5000 &&
             !middle.at("result").contains("next_offset"),
         "the last part is wrong: " + middle.dump().substr(0, 300));
  // A part of a part reads the source action from the same place.
  const auto nested = read(*first, {{"action_id", part.at("id")}, {"offset", 100}});
  Expect(nested.at("result").at("action_id") == source_id &&
             nested.at("result").at("offset") == 100 &&
             nested.at("result").at("next_offset") ==
                 100 + OfficeReflectionExecutor::kResultPartChars,
         "a part of a part did not read the source: " + nested.dump().substr(0, 300));
  Expect(tools.calls.empty(), "the office called the controller for a result part");
  // Another task and a bad offset are refused.
  const auto other = read(*second, {{"action_id", source_id}});
  Expect(other.at("state") == "failed", "a task read the result of another task");
  const auto negative = read(*first, {{"action_id", source_id}, {"offset", -5}});
  Expect(negative.at("state") == "failed", "a negative offset was accepted");
  std::filesystem::remove(path);
}

}  // namespace

int office_reflection_tests() {
  CatalogFollowsModules();
  OfficeActionsStayInTheOffice();
  ResultPartsOfOwnTask();
  OnePartInEachTurn();
  AgentKeepsTaskDuringOfficeActions();
  SkillFixWaitsForTheJob();
  RegularGoals();
  AgentWorksInTheModuleRoom();
  std::cout << "Office reflection: built-in tools and roles, office actions, the scan cursor, "
               "skill fix jobs, regular goals and module rooms passed\n";
  return 0;
}
