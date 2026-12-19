#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>

#include "naim/control/interaction/provided_context_policy.h"
#include "naim/runtime/office/office_agent_profiler.h"
#include "naim/runtime/office/office_agent_runner.h"
#include "naim/runtime/office/office_config.h"
#include "naim/runtime/office/office_controller_model.h"
#include "naim/runtime/office/office_database.h"
#include "naim/runtime/office/office_goal_card.h"
#include "naim/runtime/office/office_orchestrator.h"
#include "naim/runtime/office/office_policy.h"
#include "naim/runtime/office/office_reflection_tools.h"
#include "naim/runtime/office/office_roster_request.h"
#include "naim/runtime/office/office_server.h"
#include "naim/runtime/office/office_store.h"
#include "naim/runtime/office/office_text.h"
#include "naim/runtime/office/office_turn_time.h"

namespace {

using nlohmann::json;
using naim::HttpRequest;
using naim::office::OfficeConfig;
using naim::office::OfficeDatabase;
using naim::office::OfficeModelReply;
using naim::office::OfficeStore;

// True when the last line of a model input is the current time line.
bool EndsWithTimeLine(const std::string& text) {
  const auto start = text.rfind('\n');
  return start != std::string::npos &&
         text.compare(start + 1, 14, "Current time: ") == 0;
}

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("office_runtime_tests: " + message);
  }
}

std::filesystem::path TempDb(const std::string& name) {
  const auto path = std::filesystem::temp_directory_path() /
                    ("naim-office-" + name + "-" + std::to_string(std::random_device{}()) +
                     ".sqlite");
  std::filesystem::remove(path);
  return path;
}

void WaitFor(const std::function<bool()>& condition, const std::string& message) {
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (std::chrono::steady_clock::now() < until) {
    if (condition()) {
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  throw std::runtime_error("office_runtime_tests: timeout: " + message);
}

OfficeConfig TestConfig() {
  return OfficeConfig::FromJson(
      json{{"limits", {{"max_agents", 4}, {"max_active_workers", 2}, {"lease_seconds", 30}}},
           {"tools",
            {{"web_search", {{"effect", "read"}, {"description", "search"}}},
             {"device_action", {{"effect", "external"}, {"description", "switch a device"}}},
             {"file_delete", {{"effect", "dangerous"}, {"description", "delete a file"}}},
             {"service_restart",
              {{"effect", "dangerous"}, {"description", "restart a service"}, {"risk", "normal"}}}}},
           {"policies",
            {{"external",
              {{"allow", json::array({{{"tool", "device_action"},
                                       {"arguments", {{"device", {"kitchen_light"}}}}}})}}},
             {"dangerous",
              {{"allow", json::array({{{"tool", "file_delete"},
                                       {"arguments", {{"path", {"/tmp/cache"}}}}}})}}}}},
           {"roles",
            json::array({{{"name", "operator"},
                          {"prompt", "You control devices."},
                          {"tools", {"device_action", "file_delete", "service_restart"}}}})},
           {"rooms", json::array({{{"name", "Hands"}, {"tools", {"device_action"}}}})}},
      {"infer", "skills"});
}

std::string TaskId(OfficeStore& store, const std::string& goal_id, const std::string& key) {
  const auto goal = store.Goal(goal_id);
  for (const auto& task : goal->at("tasks")) {
    if (task.at("key") == key) {
      return task.at("id").get<std::string>();
    }
  }
  throw std::runtime_error("office_runtime_tests: no task " + key);
}

// The office asks the model for the card of a goal.
bool IsCardTurn(const json& response_format) {
  return response_format.value("type", "") == "json_schema" &&
         response_format.at("json_schema").value("name", "") == "office_goal_card";
}

std::string TaskState(OfficeStore& store, const std::string& task_id) {
  return store.Task(task_id)->at("state").get<std::string>();
}

// Stage 1: the board, leases, agents and the restart.
void LeasesAndRestart() {
  const auto path = TempDb("leases");
  const auto config = TestConfig();
  std::string goal_id;
  std::string first;
  std::string second;
  {
    OfficeStore store(path);
    store.SyncRoles(config.CatalogRoles());
    store.RecoverAfterRestart();
    goal_id = store.CreateGoal("Test goal", "test").at("id").get<std::string>();
    store.AddTasks(goal_id, json::array({{{"key", "a"}, {"title", "A"}, {"goal", "do a"},
                                          {"role", "researcher"}},
                                         {{"key", "b"}, {"title", "B"}, {"goal", "do b"},
                                          {"role", "writer"}, {"depends_on", {"a"}}}}));
    first = TaskId(store, goal_id, "a");
    second = TaskId(store, goal_id, "b");
    Expect(TaskState(store, first) == "ready", "a task without dependencies is not ready");
    Expect(TaskState(store, second) == "waiting", "a dependent task did not wait");
    const auto lease = store.LeaseNextTask(4, 30);
    Expect(lease && lease->task.at("id") == first, "the ready task was not leased");
    Expect(lease->agent.at("state") == "working", "the agent did not start working");
    Expect(!store.LeaseNextTask(4, 30), "a waiting task was leased");
    const auto summary = store.Summary();
    Expect(summary.agents == 1 && summary.working == 1 && summary.idle == 0 &&
               summary.active_goals == 1 && summary.pending_approvals == 0 &&
               summary.open_questions == 0,
           "the office summary does not count the working agent and the goal");
  }
  {
    // A restart: the agent and the board stay; the lease returns the task.
    OfficeStore store(path);
    store.SyncRoles(config.CatalogRoles());
    store.RecoverAfterRestart();
    const auto agents = store.Agents();
    Expect(agents.size() == 1 && agents.at(0).at("state") == "idle",
           "the agent did not survive the restart");
    Expect(TaskState(store, first) == "ready", "the restart did not return the leased task");
    const auto lease = store.LeaseNextTask(4, 30);
    Expect(lease && lease->agent.at("id") == agents.at(0).at("id"),
           "the task did not go back to its agent");
    // An expired lease returns the task to the board and stops the agent.
    Expect(store.RenewLease(first, lease->lease_id, -1), "the lease was not renewed");
    Expect(store.ReapExpiredLeases() == 1, "the expired lease was not reaped");
    Expect(TaskState(store, first) == "ready", "the expired lease did not return the task");
    Expect(store.Agent(agents.at(0).at("id").get<std::string>())->at("state") == "stopped",
           "the agent without heartbeat did not stop");
    Expect(!store.FinishLease(first, lease->lease_id, "done", "late"),
           "a lost lease changed the task");
    const auto again = store.LeaseNextTask(4, 30);
    Expect(again.has_value(), "a stopped agent did not take the task again");
    Expect(store.FinishLease(first, again->lease_id, "done", "result a"), "finish failed");
    store.RefreshTasks();
    Expect(TaskState(store, second) == "ready", "the dependent task did not become ready");
    // The writer role differs: a free agent takes the new role.
    const auto writer = store.LeaseNextTask(1, 30);
    Expect(writer && writer->agent.at("role") == "writer", "the role of the agent did not change");
  }
  std::filesystem::remove(path);
}

// Roles with a fixed number of agents: the office keeps that number, removes
// the free extra agents and gives the tasks of the role only to them.
void FixedRoleAgents() {
  const auto path = TempDb("fixed-agents");
  const auto roles = [](int analysis, bool planner) {
    json list = json::array({{{"name", "analysis"}, {"prompt", "You classify."}, {"priority", 0}},
                             {{"name", "action"}, {"prompt", "You plan."}, {"priority", 10}}});
    if (analysis > 0) {
      list[0]["agents"] = analysis;
      list[1]["agents"] = 1;
    }
    if (planner) {
      list.push_back({{"name", "planner"}, {"prompt", "Old role."}});
    }
    return OfficeConfig::FromJson(json{{"limits", {{"max_agents", 6}}}, {"roles", list}},
                                  {"infer"});
  };
  OfficeStore store(path);
  const auto count_role = [&](const std::string& role) {
    const auto agents = store.Agents();
    return std::count_if(agents.begin(), agents.end(),
                         [&](const json& agent) { return agent.at("role") == role; });
  };
  // On demand: three analysis calls at the same time give three agents, and
  // the old planner role gets one.
  store.SyncRoles(roles(0, true).CatalogRoles());
  std::vector<naim::office::OfficeLease> leases;
  for (int i = 0; i < 3; ++i) {
    store.CreateAppTask("analysis", "Classify", "sampleapp");
  }
  store.CreateAppTask("planner", "Plan", "sampleapp");
  while (auto lease = store.LeaseNextTask(6, 30)) {
    leases.push_back(*lease);
  }
  Expect(leases.size() == 4 && count_role("analysis") == 3 && count_role("planner") == 1,
         "on-demand roles did not start agents");
  for (const auto& lease : leases) {
    store.FinishAppTask(lease.task.at("id").get<std::string>(), lease.lease_id, true, "ok");
  }
  leases.clear();

  // Fixed numbers: two analysis agents and one action agent; the extra
  // analysis agent and the agent of the removed planner role go.
  store.SyncRoles(roles(2, false).CatalogRoles());
  store.ReconcileAgents();
  Expect(count_role("analysis") == 2 && count_role("action") == 1 && count_role("planner") == 0 &&
             store.Agents().size() == 3,
         "the office did not keep the fixed number of agents");
  store.ReconcileAgents();
  Expect(store.Agents().size() == 3, "a second reconcile changed the agents");

  // Three analysis calls: two run, the third waits for a free analysis agent.
  // The action task gets the action agent, and a researcher task gets a new
  // agent and does not take one of the fixed agents.
  std::vector<std::string> analysis;
  for (int i = 0; i < 3; ++i) {
    analysis.push_back(store.CreateAppTask("analysis", "Classify", "sampleapp").at("id").get<std::string>());
  }
  store.CreateAppTask("action", "Plan", "sampleapp");
  store.CreateAppTask("researcher", "Read", "sampleapp");
  while (auto lease = store.LeaseNextTask(6, 30)) {
    leases.push_back(*lease);
  }
  Expect(leases.size() == 4, "the fixed roles did not limit the leases");
  Expect(store.Task(analysis[2])->at("state") == "ready", "a third analysis task was leased");
  Expect(count_role("analysis") == 2 && count_role("action") == 1 && count_role("researcher") == 1,
         "a fixed agent changed its role or an extra agent was started");

  // Less agents: a working extra agent stays until its task ends.
  store.SyncRoles(roles(1, false).CatalogRoles());
  store.ReconcileAgents();
  Expect(count_role("analysis") == 2, "a working agent was removed");
  for (const auto& lease : leases) {
    if (lease.task.at("role") == "analysis") {
      store.FinishAppTask(lease.task.at("id").get<std::string>(), lease.lease_id, true, "ok");
      break;
    }
  }
  store.ReconcileAgents();
  Expect(count_role("analysis") == 1, "the free extra agent was not removed");
  std::filesystem::remove(path);
}

// A plane model that answers the profile turn and records the agent prompts.
class ProfileModel final : public naim::office::OfficeModel {
 public:
  OfficeModelReply Complete(const json& messages, const std::string& request_class, int,
                            const json& response_format) override {
    const auto system = messages.at(0).at("content").get<std::string>();
    const auto user = messages.at(1).at("content").get<std::string>();
    if (response_format.value("type", "") == "json_schema" &&
        response_format.at("json_schema").at("name") == "office_agent_profile") {
      profile_class = request_class;
      profile_user = user;
      const json profile{{"name", "Mia"},
                         {"summary", "A cheerful analyst."},
                         {"personality", "Cheerful and exact."},
                         {"speech_style", "Use short sentences."},
                         {"emoji_style", "Cats and stars."},
                         {"interests", {"cats", "charts"}},
                         {"appearance",
                          {{"description", "Red hair, green coat."},
                           {"hair_color", "#CC3322"},
                           {"eye_color", "green"},
                           {"skin_tone", "#F2D3BD"},
                           {"outfit_color", "#2E7D32"},
                           {"accent_color", "#FFD54F"},
                           {"hair_length", "long"},
                           {"accessories", {"scarf"}}}}};
      return OfficeModelReply{profile, profile.dump(), 50};
    }
    agent_system = system;
    agent_user = user;
    const json done{{"status", "done"}, {"result", "ok"}};
    return OfficeModelReply{done, done.dump(), 10};
  }

  std::string profile_class;
  std::string profile_user;
  std::string agent_system;
  std::string agent_user;
};

// Universal agents and the profiles of `office.agents`: a fixed pool that
// takes the tasks of each role without fixed agents, no agents on demand,
// profiles that follow their text, and the persona in the agent prompt.
void UniversalAgentsAndProfiles() {
  const auto path = TempDb("universal");
  const auto make = [](const json& agents) {
    return OfficeConfig::FromJson(
        json{{"limits", {{"max_agents", 6}}},
             {"roles", json::array({{{"name", "audit"}, {"prompt", "You check."},
                                     {"agents", 1}},
                                    {{"name", "analysis"}, {"prompt", "You classify."}}})},
             {"agents", agents}},
        {"infer"});
  };
  const json entries = json::array({{{"text", "Mia: cheerful, short sentences."}},
                                    {{"role", "audit"}, {"text", "Strict auditor, lists."}},
                                    {{"text", "Leo: calm."}},
                                    {{"text", "Ada: curious."}}});
  auto config = make(entries);
  Expect(config.agents.size() == 4 && config.agents[1].role == "audit" &&
             config.ToJson().at("agents").size() == 4,
         "the office config did not read office.agents");
  OfficeStore store(path);
  store.SyncRoles(config.CatalogRoles());
  store.SyncProfiles(config.agents);
  store.ReconcileAgents();
  const auto agents_of = [&](const std::string& home) {
    std::vector<json> result;
    for (const auto& agent : store.Agents()) {
      if (agent.at("home_role") == home) {
        result.push_back(agent);
      }
    }
    return result;
  };
  auto universal = agents_of("universal");
  auto audit = agents_of("audit");
  Expect(store.Agents().size() == 4 && universal.size() == 3 && audit.size() == 1,
         "the office did not start three universal agents and one audit agent");
  Expect(universal[0].at("slot") == 0 && universal[1].at("slot") == 2 &&
             universal[2].at("slot") == 3 && audit[0].at("slot") == 1 &&
             universal[0].at("role") == "universal" &&
             universal[0].at("profile_state") == "pending" &&
             universal[0].at("profile_text") == "Mia: cheerful, short sentences.",
         "the agents did not get the slots of their entries");
  store.ReconcileAgents();
  Expect(store.Agents().size() == 4, "a second reconcile changed the agents");

  // Universal agents take the tasks of roles without fixed agents. With
  // universal agents, no agent starts on demand: the fourth task waits.
  std::vector<naim::office::OfficeLease> leases;
  for (int i = 0; i < 3; ++i) {
    store.CreateAppTask("analysis", "Classify", "maglev");
  }
  const auto waiting = store.CreateAppTask("researcher", "Read", "maglev");
  while (auto lease = store.LeaseNextTask(6, 30)) {
    leases.push_back(*lease);
  }
  Expect(leases.size() == 3 && store.Agents().size() == 4 &&
             store.Task(waiting.at("id").get<std::string>())->at("state") == "ready",
         "the universal agents did not take the tasks, or an agent started on demand");
  for (const auto& lease : leases) {
    Expect(lease.agent.at("home_role") == "universal", "a task did not go to a universal agent");
    store.FinishAppTask(lease.task.at("id").get<std::string>(), lease.lease_id, true, "ok");
  }
  store.ReconcileAgents();
  for (const auto& agent : agents_of("universal")) {
    Expect(agent.at("role") == "universal", "a free universal agent kept the role of its task");
  }
  auto leased = store.LeaseNextTask(6, 30);
  Expect(leased && leased->agent.at("home_role") == "universal", "the waiting task did not go");
  store.FinishAppTask(leased->task.at("id").get<std::string>(), leased->lease_id, true, "ok");

  // One task at a time: the universal agent that is free for the longest
  // time takes the next task, also before a reconcile, so the work goes round
  // and no universal agent stays without work.
  std::set<std::string> takers;
  std::vector<int> turn;  // The slots of the takers in their order.
  for (int i = 0; i < 3; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    store.CreateAppTask("analysis", "Classify", "maglev");
    const auto next = store.LeaseNextTask(6, 30);
    Expect(next && next->agent.at("home_role") == "universal", "the next task did not go");
    takers.insert(next->agent.at("id").get<std::string>());
    turn.push_back(next->agent.at("slot").get<int>());
    store.FinishAppTask(next->task.at("id").get<std::string>(), next->lease_id, true, "ok");
  }
  Expect(takers.size() == 3, "the same universal agents took the tasks one after another (" +
                                 std::to_string(takers.size()) + " of 3 agents)");

  // Profiles: a profile of an old text is not written; a changed text waits
  // for the model again, the other profiles stay; failures end after the limit.
  store.SetProfile(2, "Leo: calm.", json{{"name", "Leo"}});
  store.SetProfile(0, "an old text", json{{"name", "Old"}});
  auto changed = entries;
  changed[0]["text"] = "Mia: cheerful, likes cats.";
  store.SyncProfiles(make(changed).agents);
  store.ReconcileAgents();
  universal = agents_of("universal");
  Expect(universal[0].at("profile_state") == "pending" &&
             universal[0].at("profile_text") == "Mia: cheerful, likes cats." &&
             universal[1].at("profile_state") == "ready" &&
             universal[1].at("profile").at("name") == "Leo",
         "the profiles did not follow their texts");
  auto job = store.NextProfileJob();
  Expect(job && job->at("slot") == 0 && job->at("role") == "", "the next profile job is wrong");
  for (int i = 0; i < naim::office::OfficeAgentProfiler::kMaxAttempts; ++i) {
    store.FailProfile(0, "Mia: cheerful, likes cats.", "no JSON",
                      naim::office::OfficeAgentProfiler::kMaxAttempts, 0);
  }
  Expect(agents_of("universal")[0].at("profile_state") == "failed",
         "the profile did not fail after the attempts");

  // The profiler: the request, the profile and its normalization.
  ProfileModel model;
  naim::office::OfficeAgentProfiler profiler(model);
  const auto profile = profiler.Interpret("", "Mia: cheerful, likes cats.", 1);
  Expect(model.profile_class == "background" &&
             model.profile_user.find("A universal agent") != std::string::npos &&
             model.profile_user.find("likes cats") != std::string::npos,
         "the profile turn is wrong: " + model.profile_user);
  Expect(profile.at("name") == "Mia" && profile.at("appearance").at("hair_color") == "#CC3322" &&
             profile.at("appearance").at("eye_color") == "#3A6FD8" &&
             profile.at("appearance").at("hair_length") == "long",
         "the profile was not normalized: " + profile.dump());
  bool refused = false;
  try {
    naim::office::OfficeAgentProfiler::Normalize(json{{"name", " "}}, 0);
  } catch (const std::runtime_error&) {
    refused = true;
  }
  Expect(refused, "a profile without a name was accepted");
  const auto bare = naim::office::OfficeAgentProfiler::Normalize(json{{"name", "Bo"}}, 0);
  Expect(bare.at("appearance").at("outfit_color") == "#E4572E" &&
             bare.at("appearance").at("hair_length") == "medium" &&
             bare.at("interests").empty(),
         "a short profile did not get the defaults: " + bare.dump());
  Expect(naim::office::OfficeAgentProfiler::Persona(json{{"profile_state", "failed"},
                                                         {"profile_text", "Speak in rhymes."}})
                 .find("The operator describes you so: Speak in rhymes.") != std::string::npos &&
             naim::office::OfficeAgentProfiler::Persona(json::object()).empty(),
         "the persona of an agent without a profile is wrong");

  // The work goes round in the order of `turn`: the agents before Mia take
  // one task each, so that Mia is then free for the longest time.
  for (const auto slot : turn) {
    if (slot == 0) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    store.CreateAppTask("analysis", "Classify", "maglev");
    const auto next = store.LeaseNextTask(6, 30);
    Expect(next && next->agent.at("slot") == slot, "the work did not go round");
    store.FinishAppTask(next->task.at("id").get<std::string>(), next->lease_id, true, "ok");
  }
  store.ReconcileAgents();
  // The worker prompt has the name and the manner of speech of its agent.
  store.SetProfile(0, "Mia: cheerful, likes cats.", profile);
  store.CreateGoal("Find facts", "maglev", nullptr,
                   json::array({{{"key", "facts"}, {"title", "Facts"}, {"goal", "Find facts"},
                                 {"role", "researcher"}}}));
  store.RefreshTasks();
  const auto lease = store.LeaseNextTask(6, 30);
  Expect(lease && lease->agent.at("slot") == 0,
         "the goal task did not go to the agent that is free for the longest time");
  const naim::office::OfficePolicy policy(config);
  naim::office::OfficeAgentRunner runner(store, model, config, policy);
  runner.Run(*lease);
  Expect(model.agent_system.find("Your name: Mia.") != std::string::npos &&
             model.agent_system.find("Use short sentences.") != std::string::npos &&
             model.agent_system.find(" Leo (role universal") != std::string::npos,
         "the worker prompt has no persona: " + model.agent_system);
  // The current time is the last line of the worker input. The system
  // prompt does not change with the time, so it keeps its prefix cache.
  Expect(EndsWithTimeLine(model.agent_user) &&
             model.agent_system.find("Current time:") == std::string::npos,
         "the worker input does not end with the current time: " + model.agent_user);

  // Fewer entries: the free universal agents of removed entries go, and the
  // audit agent loses its profile.
  store.SyncProfiles(make(json::array({{{"text", "Mia: cheerful, likes cats."}}})).agents);
  store.ReconcileAgents();
  Expect(agents_of("universal").size() == 1 && agents_of("audit").size() == 1 &&
             agents_of("audit")[0].at("slot").is_null(),
         "the office did not follow the removed entries");

  // A role without fixed agents now: its former agent is an agent on demand,
  // and with universal agents it goes.
  store.SyncRoles(OfficeConfig::FromJson(
                      json{{"roles", json::array({{{"name", "audit"}, {"prompt", "You check."}}})}},
                      {"infer"})
                      .CatalogRoles());
  store.ReconcileAgents();
  Expect(agents_of("audit").empty() && store.Agents().size() == 1,
         "the former agent of a fixed role stayed: " + store.Agents().dump());
  std::filesystem::remove(path);
}

// Application tasks: role priority, lease, finish, cancel, expiry and restart.
void AppTasksAndPriority() {
  const auto path = TempDb("app-tasks");
  const auto config = OfficeConfig::FromJson(
      json{{"limits", {{"max_agents", 4}, {"max_active_workers", 2}, {"lease_seconds", 30}}},
           {"roles", json::array({{{"name", "planner"}, {"prompt", "You plan."},
                                   {"priority", 5}},
                                  {{"name", "classifier"}, {"prompt", "You classify."},
                                   {"priority", 0}}})}},
      {"infer", "skills"});
  std::string kept;
  {
    OfficeStore store(path);
    store.SyncRoles(config.CatalogRoles());
    store.RecoverAfterRestart();
    Expect(store.Roles().at(0).at("name") == "classifier", "the roles are not in priority order");
    bool refused = false;
    try {
      store.CreateAppTask("unknown", "x", "sampleapp");
    } catch (const std::invalid_argument&) {
      refused = true;
    }
    Expect(refused, "an unknown role got an application task");

    // The planner task is older, but the classifier role has priority 0.
    const auto planner = store.CreateAppTask("planner", "Plan", "sampleapp").at("id").get<std::string>();
    const auto classifier =
        store.CreateAppTask("classifier", "Classify", "sampleapp").at("id").get<std::string>();
    Expect(store.AppTasks().size() == 2, "the board does not show two application tasks");
    std::optional<json> waited;
    std::thread waiter([&] { waited = store.WaitAppTask(classifier, 10000); });
    const auto first = store.LeaseNextTask(4, 30);
    waiter.join();
    Expect(first && first->task.at("id") == classifier, "the important role was not leased first");
    Expect(first->agent.at("room") == "infer", "the agent of an application task is not in infer");
    Expect(waited && waited->at("state") == "leased" &&
               waited->at("lease_id") == first->lease_id,
           "the waiting application did not get the lease");
    const auto second = store.LeaseNextTask(4, 30);
    Expect(second && second->task.at("id") == planner, "the planner task was not leased second");
    Expect(store.LeasedAppTasks() == 2, "the leased application tasks are not counted");

    Expect(!store.FinishAppTask(classifier, "wrong", true, ""), "a wrong lease finished a task");
    Expect(store.FinishAppTask(classifier, first->lease_id, true, "classified"),
           "the application could not finish its task");
    Expect(TaskState(store, classifier) == "done", "the finished task is not done");
    Expect(store.Agent(first->agent.at("id").get<std::string>())->at("state") == "idle",
           "the agent of the finished task is not idle");
    Expect(store.CancelAppTask(planner), "the leased task was not cancelled");
    Expect(!store.CancelAppTask(planner), "an ended task was cancelled again");
    Expect(TaskState(store, planner) == "cancelled", "the cancelled task has a wrong state");
    Expect(store.Agent(second->agent.at("id").get<std::string>())->at("state") == "idle",
           "the agent of the cancelled task is not idle");
    Expect(store.AppTasks().empty() && store.LeasedAppTasks() == 0,
           "ended application tasks stay on the board");

    // An application that does not renew its lease fails the task.
    const auto lost = store.CreateAppTask("planner", "Lost", "sampleapp").at("id").get<std::string>();
    const auto lease = store.LeaseNextTask(4, 30);
    Expect(lease && store.RenewLease(lost, lease->lease_id, -1), "the lease was not renewed");
    Expect(store.ReapExpiredLeases() >= 1, "the expired application lease was not reaped");
    Expect(TaskState(store, lost) == "failed", "the expired application task did not fail");
    Expect(!store.FinishAppTask(lost, lease->lease_id, true, ""), "a lost lease finished a task");

    kept = store.CreateAppTask("classifier", "Kept", "sampleapp").at("id").get<std::string>();
    Expect(store.LeaseNextTask(4, 30).has_value(), "the kept task was not leased");
  }
  {
    // The application runs its call outside the office: a restart keeps the lease.
    OfficeStore store(path);
    store.SyncRoles(config.CatalogRoles());
    store.RecoverAfterRestart();
    Expect(TaskState(store, kept) == "leased", "the restart dropped the application lease");
    const auto owner = store.Task(kept)->at("owner").get<std::string>();
    Expect(store.Agent(owner)->at("state") == "working", "the restart stopped the agent");
    Expect(!store.WaitAppTask("task-missing", 0).has_value(), "a missing task was found");
    // The board counts the open tasks and the tasks done in the last 24 hours.
    const auto counts = store.TaskCounts();
    Expect(counts.at("todo") == 0 && counts.at("doing") == 1 && counts.at("done") == 1,
           "the task counts are wrong: " + counts.dump());
  }
  {
    // A task done 25 hours ago is not in the count of the board.
    OfficeDatabase db(path);
    db.Exec("UPDATE tasks SET updated_at = updated_at - ? WHERE state = 'done'",
            {std::int64_t{25LL * 60 * 60 * 1000}});
  }
  {
    OfficeStore store(path);
    const auto counts = store.TaskCounts();
    Expect(counts.at("done") == 0 && counts.at("doing") == 1,
           "the board counts a task done more than 24 hours ago: " + counts.dump());
  }
  std::filesystem::remove(path);
}

std::string QueryPlan(OfficeDatabase& db, const std::string& sql) {
  std::string plan;
  for (const auto& row : db.Query("EXPLAIN QUERY PLAN " + sql, {std::string("goal-x")})) {
    plan += row.at("detail").get<std::string>() + "; ";
  }
  return plan;
}

// The goal list counts the done tasks of each goal. An office of an older
// release has only an index on tasks(goal_id): SQLite then used the state
// index and read all done tasks of the office for each goal (34 s for 8,500
// goals). The store replaces the index when it opens the database.
void GoalListIndexes() {
  const auto path = TempDb("goal-index");
  { OfficeStore store(path); }
  {
    OfficeDatabase db(path);
    db.ExecScript(
        "DROP INDEX IF EXISTS tasks_goal_state; DROP INDEX IF EXISTS goals_created; "
        "CREATE INDEX IF NOT EXISTS tasks_goal ON tasks(goal_id);");
  }
  {
    OfficeStore store(path);
    store.CreateGoal("Index goal", "test");
    Expect(store.Goals(20).size() == 1, "the goal list is wrong after the migration");
  }
  OfficeDatabase db(path);
  Expect(!db.QueryOne("SELECT name FROM sqlite_master WHERE name = 'tasks_goal'"),
         "the old task index is still there");
  const auto done = QueryPlan(
      db, "SELECT COUNT(*) FROM tasks t WHERE t.goal_id = ? AND t.state = 'done'");
  Expect(done.find("tasks_goal_state") != std::string::npos,
         "the done count of a goal does not use tasks(goal_id, state): " + done);
  const auto all = QueryPlan(db, "SELECT COUNT(*) FROM tasks t WHERE t.goal_id = ?");
  Expect(all.find("tasks_goal_state") != std::string::npos,
         "the task count of a goal does not use tasks(goal_id, state): " + all);
  const auto latest =
      QueryPlan(db, "SELECT id FROM goals WHERE id != ? ORDER BY created_at DESC LIMIT 20");
  Expect(latest.find("goals_created") != std::string::npos,
         "the latest goals do not use goals(created_at): " + latest);
  std::filesystem::remove(path);
}

// A task that waits for a tool action frees its agent, and the office cancels
// the open goals that are older than the age limit.
void ToolWaitAndOldGoals() {
  const auto path = TempDb("tool-wait");
  const auto config = TestConfig();
  OfficeStore store(path);
  store.SyncRoles(config.CatalogRoles());
  store.RecoverAfterRestart();
  const auto add_goal = [&](const std::string& text) {
    const auto goal_id = store.CreateGoal(text, "test").at("id").get<std::string>();
    store.AddTasks(goal_id, json::array({{{"key", "a"}, {"title", "A"}, {"goal", "do a"},
                                          {"role", "researcher"}}}));
    return goal_id;
  };
  const auto first_goal = add_goal("First goal");
  const auto first = TaskId(store, first_goal, "a");
  auto lease = store.LeaseNextTask(1, 30);
  Expect(lease && lease->task.at("id") == first, "the first task was not leased");
  const auto agent_id = lease->agent.at("id").get<std::string>();
  // An approved tool action that the application did not run yet.
  store.CreateAction(lease->task, agent_id, "signal_history", "read", {{"id", "e-1"}},
                     "approved", "", "automatic read");
  Expect(store.FinishLease(first, lease->lease_id, "waiting_action", ""),
         "the task did not go to waiting_action");
  const auto agent = store.Agent(agent_id);
  Expect(agent->at("state") == "idle" && agent->at("task_id").is_null(),
         "a task that waits for a tool kept its agent: " + agent->dump());
  Expect(store.Task(first)->at("owner") == agent_id, "the waiting task lost its owner");

  // The only agent takes the next task while the first task waits.
  const auto second_goal = add_goal("Second goal");
  const auto second = TaskId(store, second_goal, "a");
  lease = store.LeaseNextTask(1, 30);
  Expect(lease && lease->task.at("id") == second && lease->agent.at("id") == agent_id,
         "the agent did not take the next task while the first task waited");

  Expect(store.CancelOldGoals(60000) == 0, "a new goal was cancelled as old");
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  Expect(store.CancelOldGoals(1) == 2, "the old goals were not cancelled");
  Expect(store.Goal(first_goal)->at("state") == "cancelled" &&
             TaskState(store, first) == "cancelled" && TaskState(store, second) == "cancelled",
         "the tasks of the old goals are still open");
  Expect(store.Agent(agent_id)->at("state") == "idle",
         "the agent of a cancelled goal did not become free");
  Expect(store.CancelOldGoals(1) == 0, "a cancelled goal was cancelled again");
  std::filesystem::remove(path);
}

// Stage 2: mailboxes, the shared log, and loop detection.
void MessagesAndLoops() {
  const auto path = TempDb("messages");
  const auto config = TestConfig();
  OfficeStore store(path);
  store.SyncRoles(config.CatalogRoles());
  store.RecoverAfterRestart();
  const auto goal_id = store.CreateGoal("Loop goal", "test").at("id").get<std::string>();
  store.AddTasks(goal_id, json::array({{{"key", "a"}, {"title", "A"}, {"goal", "a"},
                                        {"role", "writer"}},
                                       {{"key", "b"}, {"title", "B"}, {"goal", "b"},
                                        {"role", "writer"}}}));
  const auto a = store.LeaseNextTask(4, 30);
  const auto b = store.LeaseNextTask(4, 30);
  Expect(a && b, "two agents did not take the tasks");
  const auto agent_a = a->agent.at("id").get<std::string>();
  const auto agent_b = b->agent.at("id").get<std::string>();
  Expect(store.PostMessage(goal_id, a->task.at("id").get<std::string>(), agent_a, agent_b, "note", "hello",
                           config.limits)
             .delivered,
         "a direct message was not delivered");
  const auto mailbox = store.TakeMailbox(agent_b);
  Expect(mailbox.size() == 1 && mailbox.at(0).at("text") == "hello",
         "the mailbox lost the message");
  Expect(store.TakeMailbox(agent_b).empty(), "a read message stayed unread");
  bool in_log = false;
  for (const auto& entry : store.Log(50)) {
    in_log = in_log || (entry.at("kind") == "message" && entry.at("payload").at("text") == "hello");
  }
  Expect(in_log, "the direct message is not in the shared log");
  Expect(!store.PostMessage(goal_id, a->task.at("id").get<std::string>(), agent_a, "agent-99", "note", "x",
                            config.limits)
              .delivered,
         "a message to an unknown agent was delivered");
  bool stopped = false;
  for (int i = 0; i < 20 && !stopped; ++i) {
    const bool forward = i % 2 == 0;
    const auto result = store.PostMessage(
        goal_id, forward ? b->task.at("id").get<std::string>() : a->task.at("id").get<std::string>(),
        forward ? agent_b : agent_a, forward ? agent_a : agent_b, "note", "again", config.limits);
    stopped = !result.delivered;
  }
  Expect(stopped, "loop detection did not stop the loop");
  Expect(TaskState(store, a->task.at("id").get<std::string>()) == "blocked" &&
             TaskState(store, b->task.at("id").get<std::string>()) == "blocked",
         "the loop did not block both tasks");
  bool loop_event = false;
  for (const auto& event : store.Events(0, 1000)) {
    loop_event = loop_event || event.at("kind") == "loop";
  }
  Expect(loop_event, "the loop is not in the event stream");
  std::filesystem::remove(path);
}

void EffectRules() {
  const auto config = TestConfig();
  const naim::office::OfficePolicy policy(config);
  const json researcher = json::array({"web_search"});
  const json operator_tools = json::array({"device_action", "file_delete"});
  Expect(policy.Decide(researcher, "web_search", json::object()).state == "approved",
         "a read action did not run automatically");
  Expect(policy.Decide(researcher, "device_action", {{"device", "kitchen_light"}}).state ==
             "refused",
         "a tool outside the role was permitted");
  const auto allowed = policy.Decide(operator_tools, "device_action", {{"device", "kitchen_light"}});
  Expect(allowed.state == "approved" && allowed.policy.find("allow[0]") != std::string::npos,
         "a permitted external action did not run with its policy");
  const auto assessed = policy.Decide(operator_tools, "device_action", {{"device", "front_door"}});
  Expect(assessed.state == "checking",
         "an external action without an allow rule did not go to the assessor");
  Expect(policy.Decide(operator_tools, "file_delete", {{"path", "/x"}}).state == "checking",
         "a dangerous action did not go to the orchestrator check");
  Expect(policy.Decide(operator_tools, "missing", json::object()).state == "refused",
         "an unknown tool was permitted");
  Expect(naim::office::OfficeControllerModel::ExtractObject("```json\n{\"a\": 1}\n```")
                 .value("a", 0) == 1,
         "a fenced JSON answer was not read");
  Expect(naim::office::OfficeControllerModel::ExtractObject("no json").is_null(),
         "text without JSON gave an object");
  // A clip in a two-byte character keeps valid UTF-8, so the JSON of a task
  // result can be written.
  const auto clipped = naim::office::Clip("абв", 3);
  Expect(clipped == "а..." && !json(clipped).dump().empty(),
         "a clip cut a UTF-8 character");
  // The controller refuses a provided-only request that does not turn off
  // the stored conversation and the web lookup.
  naim::controller::ProvidedContextPolicy().Validate(
      naim::office::OfficeControllerModel::BuildPayload(
          json::array({{{"role", "user"}, {"content", "x"}}}), 64,
          naim::office::OfficeModel::JsonObject()));
}

// A scripted plane model for the full office cycle.
class ScriptedModel final : public naim::office::OfficeModel {
 public:
  OfficeModelReply Complete(const json& messages, const std::string& request_class, int,
                            const json& response_format) override {
    const auto system = messages.at(0).at("content").get<std::string>();
    const auto user = messages.at(1).at("content").get<std::string>();
    if (IsCardTurn(response_format)) {
      ++cards_;
      return Reply({{"title", "Card"}, {"summary", "A goal of the test."}});
    }
    if (request_class == "orchestrator" && response_format.value("type", "") == "json_schema" &&
        response_format.at("json_schema").at("schema").value("required", json()) ==
            json::array({"cause"})) {
      ++schema_formats_;
    }
    if (request_class == "orchestrator") {
      ++orchestrator_turns_;
      if (EndsWithTimeLine(user) && system.find("Current time:") == std::string::npos) {
        ++orchestrator_time_lines_;
      }
      return Reply(Orchestrator(user));
    }
    if (user.find("Your task: Classify as JSON") != std::string::npos) {
      return Reply({{"status", "done"}, {"result", {{"cause", "network"}}}});
    }
    if (user.find("Your task: Classify") != std::string::npos) {
      return Reply({{"status", "done"}, {"result", "The cause is the disk."}});
    }
    const int now = ++active_;
    int peak = peak_.load();
    while (now > peak && !peak_.compare_exchange_weak(peak, now)) {
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    --active_;
    return Reply(Worker(system, user));
  }

  int peak() const { return peak_.load(); }
  int plans() const { return plans_.load(); }
  int schema_merges() const { return schema_merges_.load(); }
  int schema_formats() const { return schema_formats_.load(); }
  int cards() const { return cards_.load(); }
  int orchestrator_turns() const { return orchestrator_turns_.load(); }
  int orchestrator_time_lines() const { return orchestrator_time_lines_.load(); }

 private:
  static OfficeModelReply Reply(const json& object) {
    return OfficeModelReply{object, object.dump(), 100};
  }

  json Orchestrator(const std::string& user) {
    if (user.starts_with("A new goal")) {
      ++plans_;
      return {{"answer", nullptr},
              {"tasks",
               json::array({{{"key", "light"}, {"title", "Switch light"},
                             {"goal", "Switch on the kitchen light"}, {"role", "operator"}},
                            {{"key", "facts"}, {"title", "Collect facts"},
                             {"goal", "Collect facts"}, {"role", "researcher"}},
                            {{"key", "review"}, {"title", "Review"}, {"goal", "Check results"},
                             {"role", "reviewer"}, {"depends_on", {"light", "facts"}}}})}};
    }
    if (user.starts_with("A worker agent asks")) {
      return {{"ask_user", "Which source must I use?"}};
    }
    if (user.starts_with("All tasks of the goal ended") &&
        user.find("result_schema") != std::string::npos) {
      // The answer is the result. The first one does not match the schema (a
      // model that does not keep the format); the second one does.
      return ++schema_merges_ == 1 ? json{{"cause", 5}} : json{{"cause", "disk"}};
    }
    if (user.starts_with("All tasks of the goal ended")) {
      return {{"status", "done"}, {"result", "Light is on. Facts collected. Review passed."}};
    }
    return {{"decision", "refuse"}, {"reason", "not needed"}};
  }

  static json Worker(const std::string& system, const std::string& user) {
    if (user.find("Your task: Switch light") != std::string::npos) {
      if (user.find("\"state\":\"done\"") != std::string::npos) {
        return {{"status", "done"}, {"result", "The light is on."}};
      }
      return {{"thought", "switch"},
              {"actions", json::array({{{"tool", "device_action"},
                                        {"arguments", {{"device", "kitchen_light"}}}}})},
              {"status", "continue"}};
    }
    if (user.find("Your task: Collect facts") != std::string::npos) {
      if (user.find("Answer of the user") != std::string::npos) {
        return {{"status", "done"}, {"result", "Facts from the manual."}};
      }
      return {{"messages", json::array({{{"to", "orchestrator"}, {"kind", "question"},
                                          {"text", "Which source?"}}})},
              {"status", "continue"}};
    }
    if (system.find("role: reviewer") != std::string::npos ||
        user.find("Your task: Review") != std::string::npos) {
      return {{"status", "done"}, {"result", "Review passed."}};
    }
    return {{"status", "blocked"}, {"reason", "unknown task"}};
  }

  std::atomic<int> active_{0};
  std::atomic<int> peak_{0};
  std::atomic<int> plans_{0};
  std::atomic<int> schema_merges_{0};
  std::atomic<int> schema_formats_{0};
  std::atomic<int> cards_{0};
  std::atomic<int> orchestrator_turns_{0};
  std::atomic<int> orchestrator_time_lines_{0};
};

constexpr const char* kTestToken = "office-test-token";

// The office tests here do not use the reflection tools.
class NoReflectionTools final : public naim::office::OfficeReflectionTools {
 public:
  json Run(const std::string& tool, const json&) override {
    throw std::runtime_error("no reflection tool " + tool + " in this test");
  }
};

json Call(naim::office::OfficeServer& server, const std::string& method, const std::string& path,
          const json& body = nullptr, int expected = 200,
          const std::string& token = kTestToken) {
  HttpRequest request;
  request.method = method;
  if (!token.empty()) {
    request.headers["authorization"] = "Bearer " + token;
  }
  request.path = path.substr(0, path.find('?'));
  if (const auto query = path.find('?'); query != std::string::npos) {
    std::stringstream stream(path.substr(query + 1));
    std::string item;
    while (std::getline(stream, item, '&')) {
      const auto equals = item.find('=');
      request.query_params[item.substr(0, equals)] =
          equals == std::string::npos ? std::string() : item.substr(equals + 1);
    }
  }
  if (!body.is_null()) {
    request.body = body.dump();
  }
  const auto response = server.HandleRequest(request);
  Expect(response.status_code == expected,
         method + " " + path + " returned " + std::to_string(response.status_code) + ": " +
             response.body);
  return json::parse(response.body);
}

// Stage 3: the orchestrator plans, agents work in parallel, an external
// action runs through the application, a question goes to the user, and the
// orchestrator merges the results.
// The assessor gives each action to the user.
class ForwardModel final : public naim::office::OfficeModel {
 public:
  OfficeModelReply Complete(const json&, const std::string&, int, const json&) override {
    const json answer{{"verdict", "ask"}, {"reason", "the task needs it"}};
    return OfficeModelReply{answer, answer.dump(), 10};
  }
};

// The assessor answers from a list: one answer for each check.
class ScriptedAssessor final : public naim::office::OfficeModel {
 public:
  explicit ScriptedAssessor(std::vector<json> answers) : answers_(std::move(answers)) {}
  OfficeModelReply Complete(const json&, const std::string&, int, const json&) override {
    const auto answer = next_ < answers_.size() ? answers_[next_++] : json("no json");
    return OfficeModelReply{answer.is_object() ? answer : json(), answer.dump(), 10};
  }

 private:
  std::vector<json> answers_;
  std::size_t next_ = 0;
};

// The assessor (owner decision of 2026-12-13): "run" approves an action with
// no question, "ask" makes an approval for the user, "refuse" stops it, and a
// technical failure gives an approval for the user after the last try.
void AssessorVerdicts() {
  const auto path = TempDb("assessor");
  const auto config = TestConfig();
  OfficeStore store(path);
  store.SyncRoles(config.CatalogRoles());
  const auto goal_id = store.CreateGoal("Light the hall", "test").at("id").get<std::string>();
  store.AddTasks(goal_id, json::array({{{"key", "light"}, {"title", "Light"}, {"goal", "light"},
                                        {"role", "operator"}}}));
  const auto lease = store.LeaseNextTask(4, 30);
  Expect(lease.has_value(), "the operator task was not leased");
  const auto agent = lease->agent.at("id").get<std::string>();
  const auto make = [&](const std::string& device) {
    return store.CreateAction(lease->task, agent, "device_action", "external",
                              {{"device", device}}, "checking", "", "");
  };
  const auto run = make("hall");
  const auto ask = make("front_door");
  const auto refuse = make("oven");
  const auto silent = make("porch");
  const auto broken = make("garage");
  // A failed assessment of an action that a dangerous.allow rule matches
  // still goes to the user: a rule signs only an assessed action.
  const auto ruled = store.CreateAction(lease->task, agent, "file_delete", "dangerous",
                                        {{"path", "/tmp/cache"}}, "checking", "", "");
  std::vector<json> answers{{{"verdict", "run"}, {"reason", "a simple local switch"}},
                            {{"verdict", "ask"}, {"reason", "the door opens the house"}},
                            {{"verdict", "refuse"}, {"reason", "the task does not need it"}},
                            {{"verdict", "run"}, {"reason", ""}},
                            {{"verdict", 1}, {"reason", "a number"}},
                            {{"decision", "forward"}, {"reason", "the old answer form"}},
                            json("no json")};
  for (int i = 0; i < 3; ++i) answers.push_back(json("no json"));
  ScriptedAssessor model(answers);
  naim::office::OfficeOrchestrator orchestrator(store, model, config, "office-test");
  for (int step = 0; step < 10; ++step) {
    const auto job = store.NextOrchestratorJob();
    if (!job || job->at("kind") != "check") break;
    orchestrator.Run(*job);
  }
  const auto state_of = [&](const json& action) {
    for (const auto& item : store.Actions("", 100)) {
      if (item.at("id") == action.at("id")) return item;
    }
    throw std::runtime_error("office_runtime_tests: no action");
  };
  const auto ran = state_of(run);
  Expect(ran.at("state") == "approved" &&
             ran.at("policy").get<std::string>().find("assessor: a simple local switch") !=
                 std::string::npos,
         "a run verdict did not approve the action with the reason of the assessor");
  Expect(state_of(ask).at("state") == "awaiting_user", "an ask verdict did not wait for the user");
  Expect(state_of(refuse).at("state") == "refused" &&
             state_of(refuse).at("reason").get<std::string>().find("does not need it") !=
                 std::string::npos,
         "a refuse verdict did not refuse the action with the reason");
  Expect(state_of(silent).at("state") == "awaiting_user",
         "a run verdict without a reason did not go to the user");
  const auto failed = state_of(broken);
  Expect(failed.at("state") == "awaiting_user" &&
             failed.at("policy").get<std::string>() == "assessor failure",
         "a non-string verdict, an old answer and no JSON did not give the action to the user");
  const auto ruled_state = state_of(ruled);
  Expect(ruled_state.at("state") == "awaiting_user" &&
             ruled_state.at("policy").get<std::string>() == "assessor failure",
         "a dangerous.allow rule signed an action that was not assessed");
  Expect(store.Approvals(true).size() == 4, "the office did not make four approvals");
  std::filesystem::remove(path);
}

// Stage 4 of the campus: a rule of the plane policy signs a dangerous
// action; the other approvals and the questions go into the inbox of the
// runtime summary with the risk of their tool.
void DangerousRulesAndInbox() {
  const auto path = TempDb("dangerous");
  const auto config = TestConfig();
  OfficeStore store(path);
  store.SyncRoles(config.CatalogRoles());
  const auto goal_id = store.CreateGoal("Clean the host", "test").at("id").get<std::string>();
  store.AddTasks(goal_id, json::array({{{"key", "clean"}, {"title", "Clean"}, {"goal", "clean"},
                                        {"role", "operator"}}}));
  const auto lease = store.LeaseNextTask(4, 30);
  Expect(lease.has_value(), "the operator task was not leased");
  const auto agent = lease->agent.at("id").get<std::string>();
  const auto ruled = store.CreateAction(lease->task, agent, "file_delete", "dangerous",
                                        {{"path", "/tmp/cache"}}, "checking", "", "");
  const auto other = store.CreateAction(lease->task, agent, "file_delete", "dangerous",
                                        {{"path", "/etc"}}, "checking", "", "");
  const auto normal = store.CreateAction(lease->task, agent, "service_restart", "dangerous",
                                         {{"service", "web"}}, "checking", "", "");
  ForwardModel model;
  naim::office::OfficeOrchestrator orchestrator(store, model, config, "office-test");
  for (int step = 0; step < 3; ++step) {
    const auto job = store.NextOrchestratorJob();
    Expect(job.has_value() && job->at("kind") == "check", "a dangerous action was not checked");
    orchestrator.Run(*job);
  }
  const auto state_of = [&](const json& action) {
    for (const auto& item : store.Actions("", 100)) {
      if (item.at("id") == action.at("id")) return item;
    }
    throw std::runtime_error("office_runtime_tests: no action");
  };
  const auto signed_by_rule = state_of(ruled);
  Expect(signed_by_rule.at("state") == "approved" &&
             signed_by_rule.at("policy").get<std::string>().find("dangerous.allow[0]") !=
                 std::string::npos,
         "the dangerous rule did not sign the matching action");
  Expect(state_of(other).at("state") == "awaiting_user",
         "an action outside the rule did not wait for the user");
  Expect(store.Approvals(true).size() == 2, "the office did not make two approvals");

  store.AskUser(goal_id, lease->task.at("id").get<std::string>(), "Which folder is safe?");
  const auto summary = store.Summary(&config);
  Expect(summary.pending_approvals == 2 && summary.open_questions == 1 &&
             summary.inbox.size() == 3,
         "the summary inbox does not hold the approvals and the question");
  const auto& first = summary.inbox.at(0);
  Expect(first.kind == "approval" && first.approval_kind == "action" &&
             first.tool == "file_delete" && first.risk == "high" &&
             json::parse(first.arguments_json).at("path") == "/etc",
         "the high-risk approval lost its tool, risk or arguments");
  Expect(summary.inbox.at(1).tool == "service_restart" && summary.inbox.at(1).risk == "normal",
         "the normal-risk approval has the wrong risk");
  Expect(summary.inbox.at(2).kind == "question" &&
             summary.inbox.at(2).text == "Which folder is safe?" &&
             summary.inbox.at(2).id == goal_id && summary.inbox.at(2).goal == "Clean the host",
         "the open question is not in the inbox");
  Expect(store.Summary().inbox.at(1).risk == "high",
         "an approval without the office config did not get high risk");
  (void)normal;
  std::filesystem::remove(path);
}

// Stage 6 of the proactive UX plan: a goal waits for its approvals, an old
// approval or question ends with a typed "no answer", a cancel keeps its
// reason, a goal keeps its client fields and an approval its decider.
void ApprovalWaitAndExpiry() {
  const auto path = TempDb("expiry");
  const auto config = TestConfig();
  {
    OfficeStore store(path);
    store.SyncRoles(config.CatalogRoles());
    const auto goal = store.CreateGoal(
        "Clean the host", "maglev", nullptr,
        json::array({{{"key", "clean"}, {"title", "Clean"}, {"goal", "clean"},
                      {"role", "operator"}}}),
        "owner-1", "chat:42/turn:7");
    const auto goal_id = goal.at("id").get<std::string>();
    Expect(goal.at("state") == "running" && goal.at("owner") == "owner-1" &&
               goal.at("origin_ref") == "chat:42/turn:7",
           "the goal lost its client fields");
    const auto lease = store.LeaseNextTask(4, 30);
    Expect(lease.has_value(), "the operator task was not leased");
    const auto agent = lease->agent.at("id").get<std::string>();
    const auto task_id = lease->task.at("id").get<std::string>();
    const auto state_of_goal = [&] { return store.Goal(goal_id)->at("state").get<std::string>(); };
    const auto action_of = [&](const json& action) {
      for (const auto& item : store.Actions("", 100)) {
        if (item.at("id") == action.at("id")) return item;
      }
      throw std::runtime_error("office_runtime_tests: no action");
    };

    const auto first = store.CreateAction(lease->task, agent, "file_delete", "dangerous",
                                          {{"path", "/tmp/a"}}, "awaiting_user", "", "");
    const auto first_approval = store.CreateApproval(
        "action", first.at("id").get<std::string>(), goal_id, "Delete /tmp/a", "");
    const auto second = store.CreateAction(lease->task, agent, "file_delete", "dangerous",
                                           {{"path", "/tmp/b"}}, "awaiting_user", "", "");
    const auto second_approval = store.CreateApproval(
        "action", second.at("id").get<std::string>(), goal_id, "Delete /tmp/b", "");
    Expect(state_of_goal() == "waiting_approval", "a goal with a pending approval did not wait");
    store.SetGoalState(goal_id, "running");
    Expect(state_of_goal() == "waiting_approval",
           "a goal set to running did not keep waiting for its approval");

    const auto decided = store.DecideApproval(first_approval.at("id").get<std::string>(),
                                              "approve", "user:7");
    Expect(decided.at("state") == "approved" && decided.at("decided_by") == "user:7",
           "the approval did not record its decider");
    Expect(state_of_goal() == "waiting_approval",
           "a goal with one more pending approval did not keep waiting");
    Expect(store.ExpireApprovals(60LL * 60 * 1000) == 0, "a new approval expired");
    Expect(store.ExpireApprovals(-1000) == 1, "the old approval did not expire");
    const auto expired = store.Approvals(false);
    const auto expired_row = std::find_if(expired.begin(), expired.end(), [&](const json& row) {
      return row.at("id") == second_approval.at("id");
    });
    Expect(expired_row != expired.end() && expired_row->at("state") == "expired" &&
               expired_row->at("decided_by") == "expiry",
           "the old approval has no expired state");
    const auto refused = action_of(second);
    Expect(refused.at("state") == "refused" && refused.at("policy") == "approval expired" &&
               refused.at("reason").get<std::string>().find("No answer") != std::string::npos,
           "the action of the expired approval was not refused with a typed reason");
    Expect(action_of(first).at("state") == "approved", "the approved action changed");
    Expect(state_of_goal() == "running", "the goal did not run again after its approvals");

    store.AskUser(goal_id, task_id, "Which folder is safe?");
    Expect(state_of_goal() == "needs_input", "the question did not reach the user");
    Expect(store.ExpireQuestions(60LL * 60 * 1000) == 0, "a new question expired");
    Expect(store.ExpireQuestions(-1000) == 1, "the old question did not expire");
    const auto after = *store.Goal(goal_id);
    Expect(after.at("state") == "running" && after.at("question").is_null() &&
               after.at("question_at") == 0,
           "the goal did not go on after the expired question");
    bool typed_answer = false;
    bool expired_event = false;
    for (const auto& event : store.Events(0, 1000)) {
      const auto& payload = event.at("payload");
      typed_answer = typed_answer || (event.at("kind") == "message" &&
                                      payload.value("kind", "") == "answer" &&
                                      payload.value("to", "") == agent &&
                                      payload.value("text", "").starts_with("No answer"));
      expired_event = expired_event || (event.at("kind") == "goal" &&
                                        payload.value("expired", false));
    }
    Expect(typed_answer && expired_event, "the agent did not get the typed no answer");

    Expect(store.CancelGoal(goal_id, "user"), "the goal was not cancelled");
    Expect(store.Goal(goal_id)->at("cancel_reason") == "user",
           "the cancel did not keep its reason");
    const auto old_id = store.CreateGoal("Old goal", "test").at("id").get<std::string>();
    Expect(store.CancelOldGoals(-1000) == 1 &&
               store.Goal(old_id)->at("cancel_reason") == "age_limit",
           "the age limit did not keep its reason");
    Expect(store.FirstSeq() == 1, "the first kept event is not the first event");
  }
  std::filesystem::remove(path);
}

void FullCycle() {
  const auto path = TempDb("cycle");
  naim::office::OfficeRuntimeConfig config;
  config.plane_name = "office-test";
  config.plane_runtime_token = kTestToken;
  config.db_path = path;
  config.office = TestConfig();
  auto model = std::make_unique<ScriptedModel>();
  auto* scripted = model.get();
  naim::office::OfficeServer server(std::move(config), std::move(model),
                                    std::make_unique<NoReflectionTools>());
  server.scheduler().Start();

  Call(server, "GET", "/health", nullptr, 200, "");
  Call(server, "POST", "/v1/office/goals",
       {{"text", "Too long owner"}, {"owner", std::string(129, 'x')}}, 400);
  Call(server, "GET", "/v1/office", nullptr, 401, "");
  Call(server, "GET", "/v1/office", nullptr, 401, "wrong-token");
  Call(server, "POST", "/v1/office/goals", json::object(), 400);
  const auto goal = Call(server, "POST", "/v1/office/goals",
                         {{"text", "Switch on the light and collect facts"}}, 201);
  const auto goal_id = goal.at("id").get<std::string>();
  const auto goal_path = "/v1/office/goals/" + goal_id;

  WaitFor([&] { return !Call(server, "GET", "/v1/office/actions?state=approved")
                            .at("actions").empty(); },
          "the external action was not approved");
  const auto action = Call(server, "GET", "/v1/office/actions?state=approved").at("actions").at(0);
  Expect(action.at("tool") == "device_action" &&
             action.at("policy").get<std::string>().find("allow[0]") != std::string::npos,
         "the permitted action has no policy record");
  Call(server, "POST", "/v1/office/actions/" + action.at("id").get<std::string>() + "/result",
       {{"ok", true}, {"result", {{"state", "on"}}}});

  WaitFor([&] { return Call(server, "GET", goal_path).at("state") == "needs_input"; },
          "the worker question did not reach the user");
  Expect(Call(server, "GET", goal_path).at("question") == "Which source must I use?",
         "the orchestrator did not ask the user");
  Call(server, "POST", goal_path + "/answer", {{"text", "Use the manual"}});

  WaitFor([&] { return Call(server, "GET", goal_path).at("state") == "done"; },
          "the goal did not finish");
  const auto done = Call(server, "GET", goal_path);
  Expect(done.at("result") == "Light is on. Facts collected. Review passed.",
         "the orchestrator did not merge the result");
  Expect(done.at("tasks").size() == 3, "the plan did not make three tasks");
  for (const auto& task : done.at("tasks")) {
    Expect(task.at("state") == "done", "a task did not finish: " + task.dump());
  }
  Expect(scripted->peak() == 2, "two workers did not run at the same time (peak " +
                                    std::to_string(scripted->peak()) + ")");
  const auto state = Call(server, "GET", "/v1/office");
  bool hands = false;
  for (const auto& room : state.at("rooms")) {
    hands = hands || room.at("id") == "room:Hands";
  }
  Expect(hands && state.at("agents").size() >= 2, "the office state lost rooms or agents");
  // The orchestrator writes its idle state after the goal result.
  WaitFor([&] {
    const auto office = Call(server, "GET", "/v1/office");
    return office.at("orchestrator").at("state") == "idle" && office.at("active_workers") == 0;
  }, "the office did not become idle");

  // An application task through the API: the scheduler leases it, the
  // application renews and finishes the lease.
  Call(server, "POST", "/v1/office/tasks", {{"role", "nobody"}, {"title", "x"}}, 400);
  Call(server, "POST", "/v1/office/tasks", {{"role", "writer"}}, 400);
  const auto app_task = Call(server, "POST", "/v1/office/tasks",
                             {{"role", "writer"}, {"title", "Write"}, {"origin", "sampleapp"}}, 201);
  const auto task_path = "/v1/office/tasks/" + app_task.at("id").get<std::string>();
  const auto leased = Call(server, "GET", task_path + "?wait_ms=10000");
  Expect(leased.at("state") == "leased" && leased.at("lease_id").is_string(),
         "the scheduler did not lease the application task");
  const auto lease_id = leased.at("lease_id").get<std::string>();
  const auto busy = Call(server, "GET", "/v1/office");
  const auto counts_before = busy.at("task_counts");
  Expect(counts_before.at("doing").get<int>() >= 1, "the task counts do not count the leased task");
  Expect(busy.at("active_workers") == 1, "the application task does not take a worker place");
  const auto shown = std::find_if(busy.at("tasks").begin(), busy.at("tasks").end(),
                                  [&](const json& task) { return task.at("id") == app_task.at("id"); });
  Expect(shown != busy.at("tasks").end() && shown->at("state") == "leased" &&
             !shown->contains("lease_id"),
         "the office state does not show the leased task without its lease id");
  Call(server, "POST", task_path + "/renew", {{"lease_id", "wrong"}}, 409);
  Call(server, "POST", task_path + "/renew", {{"lease_id", lease_id}});
  Call(server, "POST", task_path + "/finish", {{"lease_id", lease_id}}, 400);
  const auto finished = Call(server, "POST", task_path + "/finish",
                             {{"lease_id", lease_id}, {"ok", true}, {"reason", "written"}});
  Expect(finished.at("state") == "done", "the finished application task is not done");
  // The done task leaves the task list of the state, but the board counts it.
  const auto counts_after = Call(server, "GET", "/v1/office").at("task_counts");
  Expect(counts_after.at("done").get<int>() == counts_before.at("done").get<int>() + 1 &&
             counts_after.at("doing").get<int>() == counts_before.at("doing").get<int>() - 1,
         "the task counts do not count the done task");
  Call(server, "POST", task_path + "/cancel", json::object(), 409);
  Call(server, "GET", "/v1/office/tasks/task-missing", nullptr, 404);
  // A task of a goal is not an application task.
  Call(server, "GET",
       "/v1/office/tasks/" + done.at("tasks").at(0).at("id").get<std::string>(), nullptr, 404);

  const auto events = Call(server, "GET", "/v1/office/events?after=0&limit=1000");
  Expect(events.at("events").size() > 10 && events.at("last_seq").get<int>() > 10,
         "the event stream is empty");
  Expect(Call(server, "GET", "/v1/office/events?after=" +
                                 std::to_string(events.at("last_seq").get<int>()) + "&wait_ms=50")
             .at("events")
             .empty(),
         "the long poll returned old events");
  Call(server, "POST", goal_path + "/cancel", json::object(), 409);
  server.scheduler().Stop();
  std::filesystem::remove(path);
}

// A goal from an application: its tasks start without a plan, and the result
// must match the result schema of the goal.
void GoalTasksAndResultSchema() {
  const auto path = TempDb("goal-schema");
  naim::office::OfficeRuntimeConfig config;
  config.plane_name = "office-test";
  config.plane_runtime_token = kTestToken;
  config.db_path = path;
  config.office = TestConfig();
  auto model = std::make_unique<ScriptedModel>();
  auto* scripted = model.get();
  naim::office::OfficeServer server(std::move(config), std::move(model),
                                    std::make_unique<NoReflectionTools>());
  server.scheduler().Start();

  const json schema{{"type", "object"},
                    {"required", {"cause"}},
                    {"properties", {{"cause", {{"type", "string"}}}}}};
  const json classify{{"key", "classify"},
                      {"title", "Classify"},
                      {"goal", "Classify the incident"},
                      {"role", "researcher"}};
  const json audit{{"key", "audit"},
                   {"title", "Audit"},
                   {"goal", "Audit the classification"},
                   {"role", "reviewer"},
                   {"depends_on", {"classify"}}};
  const auto post = [&](const json& body, int expected) {
    return Call(server, "POST", "/v1/office/goals", body, expected);
  };
  post({{"text", "x"}, {"result_schema", "text"}}, 400);
  post({{"text", "x"}, {"result_schema", {{"$ref", "#/definitions/missing"}}}}, 400);
  post({{"text", "x"}, {"tasks", json::array()}}, 400);
  post({{"text", "x"},
        {"tasks", json::array({{{"key", "a"}, {"goal", "a"}, {"role", "nobody"}}})}},
       400);
  post({{"text", "x"}, {"tasks", json::array({classify, classify})}}, 400);
  post({{"text", "x"}, {"tasks", json::array({audit, classify})}}, 400);
  const auto goal = post({{"text", "Classify the disk incident"},
                          {"result_schema", schema},
                          {"tasks", json::array({classify, audit})}},
                         201);
  Expect(goal.at("state") == "running" && goal.at("tasks").size() == 2 &&
             goal.at("result_schema") == schema,
         "the goal with tasks did not start without a plan: " + goal.dump());
  const auto goal_path = "/v1/office/goals/" + goal.at("id").get<std::string>();
  WaitFor([&] { return Call(server, "GET", goal_path).at("state") == "done"; },
          "the goal with a result schema did not finish");
  const auto done = Call(server, "GET", goal_path);
  Expect(json::parse(done.at("result").get<std::string>()) == json{{"cause", "disk"}},
         "the goal result does not match the schema: " + done.dump());
  Expect(done.at("failures") == 1 && scripted->schema_merges() == 2,
         "the result that did not match the schema was not merged again");
  Expect(scripted->schema_formats() == 2,
         "the merge turns did not ask for the result schema as structured output");
  Expect(scripted->plans() == 0, "the orchestrator planned a goal with given tasks");
  Expect(scripted->orchestrator_turns() > 0 &&
             scripted->orchestrator_time_lines() == scripted->orchestrator_turns(),
         "an orchestrator input does not end with the current time");
  WaitFor([&] { return Call(server, "GET", goal_path).at("card_state") == "ready"; },
          "the goal did not get its card");
  Expect(Call(server, "GET", goal_path).at("card_title") == "Card" && scripted->cards() >= 1,
         "the card of the goal is not in the goal");

  // The only task gives a result in the schema: the goal ends without a merge
  // turn of the orchestrator.
  const auto direct = post({{"text", "Classify the network incident"},
                            {"result_schema", schema},
                            {"tasks", json::array({{{"key", "classify"},
                                                    {"title", "Classify as JSON"},
                                                    {"goal", "Classify the incident"},
                                                    {"role", "researcher"}}})}},
                           201);
  const auto direct_path = "/v1/office/goals/" + direct.at("id").get<std::string>();
  WaitFor([&] { return Call(server, "GET", direct_path).at("state") == "done"; },
          "the goal with a schema result of its task did not finish");
  const auto direct_done = Call(server, "GET", direct_path);
  Expect(json::parse(direct_done.at("result").get<std::string>()) == json{{"cause", "network"}} &&
             direct_done.at("failures") == 0 && scripted->schema_merges() == 2,
         "the task result in the schema did not become the goal result: " + direct_done.dump());

  // A task without a result fails the goal; no merge turn makes up a result.
  const auto lost = post({{"text", "Classify the power incident"},
                          {"result_schema", schema},
                          {"tasks", json::array({{{"key", "lost"},
                                                  {"title", "Unknown work"},
                                                  {"goal", "Classify the incident"},
                                                  {"role", "researcher"}}})}},
                         201);
  const auto lost_path = "/v1/office/goals/" + lost.at("id").get<std::string>();
  WaitFor([&] { return Call(server, "GET", lost_path).at("state") == "failed"; },
          "the goal with a failed task did not fail");
  const auto lost_failed = Call(server, "GET", lost_path);
  Expect(lost_failed.at("result").get<std::string>().starts_with("Tasks without a result: lost") &&
             scripted->schema_merges() == 2 && scripted->schema_formats() == 2,
         "the goal with a failed task got a merge turn: " + lost_failed.dump());
  server.scheduler().Stop();
  std::filesystem::remove(path);
}

// A plane model that answers the card turn and records it.
class CardModel final : public naim::office::OfficeModel {
 public:
  OfficeModelReply Complete(const json& messages, const std::string& request_class, int,
                            const json& response_format) override {
    card_class = request_class;
    card_user = messages.at(1).at("content").get<std::string>();
    card_turn = IsCardTurn(response_format);
    const json card{{"title", "  Check the disk\nof node-1 "},
                    {"summary", "Find why the disk of node-1 fills up."}};
    return OfficeModelReply{card, card.dump(), 20};
  }

  std::string card_class;
  std::string card_user;
  bool card_turn = false;
};

// The card of a goal: each new goal gets a card job, the newest goal first.
// The model reads the data of a task without the instructions before it.
// A failed card gets new attempts until the limit.
void GoalCards() {
  using naim::office::OfficeGoalCard;
  const auto path = TempDb("cards");
  const auto config = TestConfig();
  OfficeStore store(path);
  store.SyncRoles(config.CatalogRoles());
  const auto old_id = store.CreateGoal("Write the weekly report", "operator").at("id");
  const json task{{"key", "check"},
                  {"title", "sampleapp.disk-check"},
                  {"goal", "You are the classifier. Follow these rules.\n"
                           "{\"node\":\"node-1\",\"disk_used\":\"91%\"}"},
                  {"role", "researcher"}};
  const auto goal_id =
      store.CreateGoal("SampleApp sampleapp.disk-check (analysis-1)", "sampleapp", nullptr, json::array({task}))
          .at("id");
  Expect(store.Goal(goal_id.get<std::string>())->at("card_state") == "pending",
         "a new goal did not wait for its card");

  auto job = store.NextCardJob(OfficeGoalCard::kMaxAgeMs);
  Expect(job && job->at("id") == goal_id && job->at("tasks").size() == 1,
         "the newest goal did not get the first card job");
  CardModel model;
  const auto card = OfficeGoalCard(model).Write(*job);
  Expect(model.card_class == "background" && model.card_turn &&
             model.card_user.find("SampleApp sampleapp.disk-check") != std::string::npos &&
             model.card_user.find("\"node\":\"node-1\"") != std::string::npos &&
             model.card_user.find("You are the classifier") == std::string::npos,
         "the card turn is wrong: " + model.card_user);
  Expect(card.at("title") == "Check the disk of node-1" &&
             card.at("summary") == "Find why the disk of node-1 fills up.",
         "the card was not normalized: " + card.dump());
  store.SetCard(goal_id.get<std::string>(), card);
  const auto ready = store.Goal(goal_id.get<std::string>());
  Expect(ready->at("card_state") == "ready" && ready->at("card_title") == card.at("title") &&
             ready->at("card_summary") == card.at("summary"),
         "the card is not in the goal: " + ready->dump());

  // The old goal is next. A failure waits for the retry time; after the
  // attempts the card is failed and gets no job.
  job = store.NextCardJob(OfficeGoalCard::kMaxAgeMs);
  Expect(job && job->at("id") == old_id, "the old goal did not get its card job");
  store.FailCard(old_id.get<std::string>(), "no JSON", OfficeGoalCard::kMaxAttempts, 60000);
  Expect(!store.NextCardJob(OfficeGoalCard::kMaxAgeMs), "a failed card got a job before its retry time");
  for (int i = 1; i < OfficeGoalCard::kMaxAttempts; ++i) {
    store.FailCard(old_id.get<std::string>(), "no JSON", OfficeGoalCard::kMaxAttempts, 0);
  }
  Expect(store.Goal(old_id.get<std::string>())->at("card_state") == "failed" &&
             !store.NextCardJob(OfficeGoalCard::kMaxAgeMs),
         "the card did not fail after the attempts");

  // A card that waits too long gets no job: the view shows the goal text.
  const auto late_id = store.CreateGoal("Check the backup", "operator").at("id");
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  Expect(!store.NextCardJob(1) &&
             store.Goal(late_id.get<std::string>())->at("card_state") == "failed",
         "an old card was not failed");

  bool refused = false;
  try {
    OfficeGoalCard::Normalize(json{{"title", " \n "}, {"summary", "x"}});
  } catch (const std::runtime_error&) {
    refused = true;
  }
  Expect(refused, "a card without a title was accepted");
  const auto long_text = std::string(OfficeGoalCard::kMaxInputChars * 2, 'x');
  Expect(OfficeGoalCard::Input(json{{"text", long_text}}).size() <=
             OfficeGoalCard::kMaxInputChars + 3,
         "the card input was not clipped");
  std::filesystem::remove(path);
}

// The agent with a profile slot, or null.
json AgentOfSlot(OfficeStore& store, int slot) {
  for (const auto& agent : store.Agents()) {
    if (agent.at("slot") == slot) {
      return agent;
    }
  }
  return nullptr;
}

std::optional<json> FailedRosterRequest(const json& body, bool new_agent) {
  try {
    if (new_agent) {
      naim::office::OfficeRosterRequest::ForNewAgent(body);
    } else {
      naim::office::OfficeRosterRequest::ForChange(body);
    }
  } catch (const std::invalid_argument& error) {
    return json(error.what());
  }
  return std::nullopt;
}

// The roster at runtime: a runtime universal agent stays after a reconcile
// and a restart, a removed `office.agents` entry does not come back until its
// text changes, and a change of an entry wins over the configuration.
void RuntimeRoster() {
  using naim::office::OfficeRosterRequest;
  const auto path = TempDb("roster");
  const auto make = [](const json& agents) {
    return OfficeConfig::FromJson(
        json{{"roles", json::array({{{"name", "audit"}, {"prompt", "You check."},
                                     {"agents", 1}}})},
             {"agents", agents}},
        {"infer"});
  };
  const json entries = json::array({{{"text", "Mia: cheerful."}},
                                    {{"role", "audit"}, {"text", "Strict auditor."}},
                                    {{"text", "Leo: calm."}}});
  const auto config = make(entries);

  Expect(FailedRosterRequest(json::object(), true).has_value() &&
             FailedRosterRequest({{"text", " \n "}}, true).has_value() &&
             FailedRosterRequest({{"text", std::string(2001, 'x')}}, true).has_value() &&
             FailedRosterRequest({{"text", "x"}, {"role", 5}}, true).has_value() &&
             FailedRosterRequest({{"text", "x"}, {"overrides", "red"}}, true).has_value() &&
             FailedRosterRequest({{"text", "x"},
                                  {"overrides", {{"note", std::string(4100, 'x')}}}},
                                 true)
                 .has_value() &&
             FailedRosterRequest(json::object(), false).has_value() &&
             FailedRosterRequest({{"text", "x"}, {"role", "audit"}}, false).has_value() &&
             !FailedRosterRequest({{"overrides", nullptr}}, false).has_value(),
         "a roster request was not checked");
  const auto trimmed = OfficeRosterRequest::ForNewAgent({{"text", "  Zoe: quiet.\n"}});
  Expect(trimmed.text() == "Zoe: quiet." && trimmed.role().empty() && !trimmed.has_overrides(),
         "a roster request was not read");

  std::string leo;
  std::string zoe;
  {
    OfficeStore store(path);
    store.SyncRoles(config.CatalogRoles());
    store.SyncProfiles(config.agents);
    store.ReconcileAgents();
    Expect(store.Agents().size() == 3, "the configured agents did not start");
    const auto added = store.AddAgent(OfficeRosterRequest::ForNewAgent(
        {{"text", " Zoe: quiet. "}, {"overrides", {{"name", "Zoe"}, {"home_room", "library"}}}}));
    Expect(added.has_value(), "the runtime agent was not added");
    // The add starts the agent of the new slot in the same call.
    Expect(added->at("slot") == OfficeStore::kFirstRuntimeSlot && added->at("role") == "" &&
               added->at("agent").at("slot") == OfficeStore::kFirstRuntimeSlot,
           "the runtime agent did not get the first runtime slot: " + added->dump());
    store.ReconcileAgents();
    const auto agent = AgentOfSlot(store, OfficeStore::kFirstRuntimeSlot);
    Expect(store.Agents().size() == 4 && !agent.is_null() && agent.at("home_role") == "universal" &&
               agent.at("profile_source") == "runtime" &&
               agent.at("profile_text") == "Zoe: quiet." &&
               agent.at("profile_state") == "pending" &&
               agent.at("overrides").at("name") == "Zoe",
           "the runtime universal agent was not started: " + agent.dump());
    zoe = agent.at("id").get<std::string>();
    Expect(AgentOfSlot(store, 0).at("profile_source") == "config" &&
               AgentOfSlot(store, 0).at("overrides").is_null(),
           "a configured agent has the wrong profile source");

    leo = AgentOfSlot(store, 2).at("id").get<std::string>();
    Expect(store.RemoveAgent(leo) && !store.RemoveAgent(leo) && !store.RemoveAgent("agent-none"),
           "the removal of an agent is wrong");
    store.ReconcileAgents();
    Expect(store.Agents().size() == 3 && AgentOfSlot(store, 2).is_null(),
           "the removed configured agent came back");
  }
  {
    // A restart with the same configuration.
    OfficeStore store(path);
    store.SyncRoles(config.CatalogRoles());
    store.SyncProfiles(config.agents);
    store.RecoverAfterRestart();
    store.ReconcileAgents();
    const auto runtime_agent = AgentOfSlot(store, OfficeStore::kFirstRuntimeSlot);
    Expect(store.Agents().size() == 3 && AgentOfSlot(store, 2).is_null() &&
               !runtime_agent.is_null() && runtime_agent.at("id") == zoe,
           "the roster did not survive the restart: " + store.Agents().dump());
    // The removed entry gets no profile job.
    store.SetProfile(0, "Mia: cheerful.", json{{"name", "Mia"}});
    store.SetProfile(1, "Strict auditor.", json{{"name", "Rex"}});
    const auto job = store.NextProfileJob();
    Expect(job && job->at("slot") == OfficeStore::kFirstRuntimeSlot,
           "the next profile job is not the runtime agent");
    // A second runtime agent gets the next slot.
    Expect(store.AddAgent(OfficeRosterRequest::ForNewAgent({{"text", "Ivy"}}))->at("slot") ==
               OfficeStore::kFirstRuntimeSlot + 1,
           "the runtime slots are not in order");

    // A changed text of the entry brings the removed agent back.
    auto changed = entries;
    changed[2]["text"] = "Leo: calm, likes tea.";
    store.SyncProfiles(make(changed).agents);
    store.ReconcileAgents();
    const auto back = AgentOfSlot(store, 2);
    Expect(store.Agents().size() == 5 && !back.is_null() && back.at("id") != leo &&
               back.at("profile_text") == "Leo: calm, likes tea.",
           "a changed entry did not bring the agent back");

    // A change through the API wins over the configured entry.
    const auto mia = AgentOfSlot(store, 0).at("id").get<std::string>();
    const auto updated =
        store.UpdateAgent(mia, OfficeRosterRequest::ForChange({{"text", "Mia: loud."}}));
    Expect(updated && updated->at("profile_text") == "Mia: loud." &&
               updated->at("profile_state") == "pending" &&
               updated->at("profile_source") == "runtime" && updated->at("profile").is_null(),
           "the text of the agent did not change");
    store.SyncProfiles(make(changed).agents);
    Expect(AgentOfSlot(store, 0).at("profile_text") == "Mia: loud.",
           "the configuration replaced a change of the API");
    const auto cleared =
        store.UpdateAgent(zoe, OfficeRosterRequest::ForChange({{"overrides", nullptr}}));
    Expect(cleared && cleared->at("overrides").is_null() &&
               cleared->at("profile_text") == "Zoe: quiet.",
           "null did not clear the overrides");
    Expect(!store.UpdateAgent("agent-none", OfficeRosterRequest::ForChange({{"text", "x"}})),
           "an unknown agent was changed");
    // The runtime agent goes with its profile.
    Expect(store.RemoveAgent(zoe), "the runtime agent was not removed");
    store.ReconcileAgents();
    Expect(AgentOfSlot(store, OfficeStore::kFirstRuntimeSlot).is_null() &&
               store.Agents().size() == 4,
           "the runtime agent came back");
    const auto log = store.Log(100);
    Expect(std::count_if(log.begin(), log.end(),
                         [](const json& event) { return event.at("kind") == "roster"; }) == 6,
           "the log does not have the roster events");

    // An entry with a text of the API that is then removed waits for a change
    // of its configured text, not of the API text.
    Expect(store.RemoveAgent(mia), "the changed configured agent was not removed");
    store.SyncProfiles(make(changed).agents);
    store.ReconcileAgents();
    Expect(AgentOfSlot(store, 0).is_null() && store.Agents().size() == 3,
           "the removed agent with a text of the API came back without a change");
    auto changed_again = changed;
    changed_again[0]["text"] = "Mia: cheerful, sings.";
    store.SyncProfiles(make(changed_again).agents);
    store.ReconcileAgents();
    const auto mia_back = AgentOfSlot(store, 0);
    Expect(!mia_back.is_null() && mia_back.at("profile_text") == "Mia: cheerful, sings." &&
               mia_back.at("profile_source") == "config" && store.Agents().size() == 4,
           "a new configured text did not bring the removed agent back: " + mia_back.dump());
  }
  std::filesystem::remove(path);
}

// A removed agent loses its leases: the goal task goes back to the board for
// another agent, the application task fails, and a waiting task loses its
// owner.
void RosterRemovalLeases() {
  const auto path = TempDb("roster-leases");
  auto config = TestConfig();
  config.agents = {{"", "Mia"}, {"", "Leo"}, {"", "Ada"}};
  OfficeStore store(path);
  store.SyncRoles(config.CatalogRoles());
  store.SyncProfiles(config.agents);
  store.ReconcileAgents();
  const auto goal_id = store.CreateGoal("Find facts", "test", nullptr,
                                        json::array({{{"key", "facts"}, {"title", "Facts"},
                                                      {"goal", "Find facts"},
                                                      {"role", "researcher"}}}))
                           .at("id")
                           .get<std::string>();
  const auto task_id = TaskId(store, goal_id, "facts");
  const auto lease = store.LeaseNextTask(4, 30);
  Expect(lease && lease->task.at("id") == task_id, "the goal task was not leased");
  const auto first = lease->agent.at("id").get<std::string>();
  Expect(store.RemoveAgent(first), "the working agent was not removed");
  const auto returned = store.Task(task_id);
  Expect(returned->at("state") == "ready" && returned->at("owner").is_null() &&
             returned->at("lease_id").is_null(),
         "the leased task did not go back to the board: " + returned->dump());
  Expect(!store.RenewLease(task_id, lease->lease_id, 30) &&
             !store.FinishLease(task_id, lease->lease_id, "done", "late"),
         "the lease of the removed agent still works");
  // The runner of the removed agent ends its model call: it writes no action
  // and no message.
  Expect(store.CreateAction(lease->task, first, "web_search", "read", {{"q", "x"}}, "approved",
                            "", "")
                 .is_null() &&
             store.TaskActions(task_id).empty(),
         "the removed agent wrote an action");
  const auto message = store.PostMessage(goal_id, task_id, first, "orchestrator", "question",
                                         "Which source?", config.limits);
  Expect(!message.delivered && store.Agent(first) == std::nullopt,
         "the removed agent sent a message");
  const auto next = store.LeaseNextTask(4, 30);
  Expect(next && next->task.at("id") == task_id && next->agent.at("id") != first,
         "another agent did not take the task");

  // The task waits for an answer and keeps its owner; the owner leaves.
  const auto second = next->agent.at("id").get<std::string>();
  Expect(store.FinishLease(task_id, next->lease_id, "waiting_answer"), "the task did not wait");
  Expect(store.Task(task_id)->at("owner") == second, "the waiting task lost its owner");
  Expect(store.RemoveAgent(second), "the owner was not removed");
  Expect(store.Task(task_id)->at("owner").is_null() &&
             store.Task(task_id)->at("state") == "waiting_answer",
         "the waiting task kept the removed owner");

  // An application task fails when its agent leaves.
  const auto app = store.CreateAppTask("writer", "Write", "test").at("id").get<std::string>();
  const auto app_lease = store.LeaseNextTask(4, 30);
  Expect(app_lease && app_lease->task.at("id") == app, "the application task was not leased");
  Expect(store.RemoveAgent(app_lease->agent.at("id").get<std::string>()),
         "the agent of the application task was not removed");
  const auto failed = store.WaitAppTask(app, 0);
  Expect(failed && failed->at("state") == "failed" &&
             failed->at("result") == "The agent left the office.",
         "the application task did not fail: " + failed->dump());
  Expect(!store.FinishAppTask(app, app_lease->lease_id, true, "late"),
         "the lease of the application task still works");
  Expect(store.Agents().empty(), "an agent stayed");

  // All universal agents are removed: the office stays an office of
  // universal agents, so no agent starts on demand and none comes back.
  store.CreateGoal("More facts", "test", nullptr,
                   json::array({{{"key", "more"}, {"title", "More"}, {"goal", "More facts"},
                                 {"role", "researcher"}}}));
  Expect(!store.LeaseNextTask(4, 30) && store.Agents().empty(),
         "an agent started on demand after the removal of the universal agents");
  store.ReconcileAgents();
  store.SyncRoles(config.CatalogRoles());
  store.SyncProfiles(config.agents);
  store.ReconcileAgents();
  Expect(!store.LeaseNextTask(4, 30) && store.Agents().empty(),
         "a reconcile started agents again: " + store.Agents().dump());
  std::filesystem::remove(path);
}

// A removed agent of a role with fixed agents that has an `office.agents`
// entry: the entry stays as removed and the role keeps one agent less, also
// after a sync of the same configuration.
void RosterFixedRoleSeed() {
  using naim::office::OfficeRosterRequest;
  const auto path = TempDb("roster-fixed-seed");
  const auto config = OfficeConfig::FromJson(
      json{{"roles", json::array({{{"name", "audit"}, {"prompt", "You check."}, {"agents", 2}}})},
           {"agents", json::array({{{"role", "audit"}, {"text", "Rex: strict."}}})}},
      {"infer"});
  OfficeStore store(path);
  const auto audit_agents = [&] {
    const auto agents = store.Agents();
    std::vector<json> result;
    for (const auto& agent : agents) {
      if (agent.at("role") == "audit") {
        result.push_back(agent);
      }
    }
    return result;
  };
  const auto sync = [&] {
    store.SyncRoles(config.CatalogRoles());
    store.SyncProfiles(config.agents);
    store.ReconcileAgents();
  };
  sync();
  const auto rex = AgentOfSlot(store, 0);
  Expect(audit_agents().size() == 2 && !rex.is_null() && rex.at("role") == "audit",
         "the audit agents did not start: " + store.Agents().dump());
  Expect(store.RemoveAgent(rex.at("id").get<std::string>()), "the audit agent was not removed");
  store.ReconcileAgents();
  Expect(audit_agents().size() == 1 && store.Role("audit")->at("agents") == 1 &&
             AgentOfSlot(store, 0).is_null() && audit_agents()[0].at("slot").is_null(),
         "the removal of the audit agent with an entry is wrong: " + store.Agents().dump());
  sync();
  Expect(audit_agents().size() == 1 && store.Role("audit")->at("agents") == 1 &&
             AgentOfSlot(store, 0).is_null() && !store.NextProfileJob(),
         "a sync of the same configuration brought the removed audit agent back");
  std::filesystem::remove(path);
}

// An office database of an older release: the store adds the new columns
// and tables, and the agents and profiles stay.
void RosterSchemaMigration() {
  using naim::office::OfficeRosterRequest;
  const auto path = TempDb("roster-migration");
  {
    OfficeDatabase db(path);
    db.ExecScript(R"SQL(
CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT NOT NULL);
CREATE TABLE roles(
  name TEXT PRIMARY KEY, prompt TEXT NOT NULL, tools_json TEXT NOT NULL,
  source TEXT NOT NULL, approved INTEGER NOT NULL, created_at INTEGER NOT NULL,
  priority INTEGER NOT NULL DEFAULT 100, agents INTEGER NOT NULL DEFAULT 0);
CREATE TABLE agents(
  id TEXT PRIMARY KEY, role TEXT NOT NULL, state TEXT NOT NULL, task_id TEXT,
  room TEXT NOT NULL, heartbeat_at INTEGER NOT NULL, tokens INTEGER NOT NULL DEFAULT 0,
  turns INTEGER NOT NULL DEFAULT 0, created_at INTEGER NOT NULL,
  home_role TEXT NOT NULL DEFAULT '', slot INTEGER);
CREATE TABLE profiles(
  slot INTEGER PRIMARY KEY, role TEXT NOT NULL, text TEXT NOT NULL, state TEXT NOT NULL,
  profile_json TEXT, error TEXT NOT NULL DEFAULT '', attempts INTEGER NOT NULL DEFAULT 0,
  next_at INTEGER NOT NULL DEFAULT 0, updated_at INTEGER NOT NULL);
INSERT INTO meta(key, value) VALUES('next_agent', '2');
INSERT INTO meta(key, value) VALUES('next_profile_slot', 'damaged');
INSERT INTO agents(id, role, state, room, heartbeat_at, created_at, home_role, slot)
  VALUES('agent-1', 'universal', 'idle', 'agent:agent-1', 1, 1, 'universal', 0);
INSERT INTO profiles(slot, role, text, state, profile_json, updated_at)
  VALUES(0, '', 'Mia: cheerful.', 'ready', '{"name":"Mia"}', 1);
)SQL");
  }
  OfficeStore store(path);
  {
    OfficeDatabase check(path);
    std::set<std::string> columns;
    for (const auto& row : check.Query("PRAGMA table_info(profiles)")) {
      columns.insert(row.at("name").get<std::string>());
    }
    for (const auto* column : {"source", "removed", "overrides_json", "config_text"}) {
      Expect(columns.contains(column), std::string("the profiles have no column ") + column);
    }
    for (const auto* table : {"role_agents", "limit_overrides"}) {
      Expect(check.QueryOne("SELECT name FROM sqlite_master WHERE type = 'table' AND name = ?",
                            {std::string(table)})
                 .has_value(),
             std::string("the store did not make the table ") + table);
    }
  }
  const auto agents = store.Agents();
  Expect(agents.size() == 1 && agents.at(0).at("id") == "agent-1" &&
             agents.at(0).at("profile_source") == "config" &&
             agents.at(0).at("profile").at("name") == "Mia" &&
             agents.at(0).at("overrides").is_null(),
         "the agents of the older database did not load: " + agents.dump());
  const auto config = OfficeConfig::FromJson(
      json{{"agents", json::array({{{"text", "Mia: cheerful."}}})}}, {"infer"});
  store.SyncRoles(config.CatalogRoles());
  store.SyncProfiles(config.agents);
  store.ReconcileAgents();
  Expect(store.Agents().size() == 1 && AgentOfSlot(store, 0).at("id") == "agent-1" &&
             AgentOfSlot(store, 0).at("profile_state") == "ready",
         "the sync changed the profile of the older database");
  // A damaged slot counter does not stop the add.
  const auto added = store.AddAgent(OfficeRosterRequest::ForNewAgent({{"text", "Zoe"}}));
  Expect(added && added->at("slot") == OfficeStore::kFirstRuntimeSlot,
         "the add with a damaged slot counter failed");
  std::filesystem::remove(path);
}

// Runtime agents of a role with fixed agents: the number of the role follows
// the roster and survives a sync of the same catalog; a new configured number
// drops the runtime number.
void RosterFixedRole() {
  using naim::office::OfficeRosterRequest;
  const auto path = TempDb("roster-fixed");
  const auto catalog = [](int audit) {
    return OfficeConfig::FromJson(
               json{{"roles", json::array({{{"name", "audit"}, {"prompt", "You check."},
                                            {"agents", audit}}})}},
               {"infer"})
        .CatalogRoles();
  };
  OfficeStore store(path);
  const auto audit_agents = [&] {
    const auto agents = store.Agents();
    std::vector<json> result;
    for (const auto& agent : agents) {
      if (agent.at("role") == "audit") {
        result.push_back(agent);
      }
    }
    return result;
  };
  store.SyncRoles(catalog(1));
  store.ReconcileAgents();
  Expect(audit_agents().size() == 1, "the fixed role did not start its agent");

  const auto added =
      store.AddAgent(OfficeRosterRequest::ForNewAgent({{"text", "Second auditor"}, {"role", "audit"}}));
  Expect(added && added->at("role") == "audit" && store.Role("audit")->at("agents") == 2,
         "the role did not get one agent more");
  store.ReconcileAgents();
  Expect(audit_agents().size() == 2, "the second agent of the role did not start");
  store.SyncRoles(catalog(1));
  store.ReconcileAgents();
  Expect(store.Role("audit")->at("agents") == 2 && audit_agents().size() == 2,
         "a sync of the same catalog dropped the runtime number");

  bool refused = false;
  try {
    store.AddAgent(OfficeRosterRequest::ForNewAgent({{"text", "x"}, {"role", "writer"}}));
  } catch (const std::invalid_argument&) {
    refused = true;
  }
  Expect(refused, "an agent of a role without fixed agents was added");

  for (const auto& agent : audit_agents()) {
    Expect(store.RemoveAgent(agent.at("id").get<std::string>()), "an audit agent was not removed");
  }
  store.ReconcileAgents();
  Expect(audit_agents().empty() && store.Role("audit")->at("agents") == 0,
         "the role did not keep zero agents");
  store.SyncRoles(catalog(1));
  store.ReconcileAgents();
  Expect(audit_agents().empty(), "a sync of the same catalog started the removed agents");
  store.AddAgent(OfficeRosterRequest::ForNewAgent({{"text", "Back"}, {"role", "audit"}}));
  store.ReconcileAgents();
  Expect(audit_agents().size() == 1, "the role at zero agents did not take a new agent");

  // A new configured number replaces the runtime number.
  store.SyncRoles(catalog(3));
  store.ReconcileAgents();
  Expect(store.Role("audit")->at("agents") == 3 && audit_agents().size() == 3,
         "a new configured number did not drop the runtime number");
  std::filesystem::remove(path);
}

// The runtime limits: the overrides change the limits in use, a full queue
// refuses a new goal, and null removes an override.
void RosterLimits() {
  const auto path = TempDb("roster-limits");
  naim::office::OfficeRuntimeConfig config;
  config.plane_name = "office-test";
  config.plane_runtime_token = kTestToken;
  config.db_path = path;
  config.office = TestConfig();
  const auto configured = config.office.limits;
  naim::office::OfficeServer server(std::move(config), std::make_unique<ScriptedModel>(),
                                    std::make_unique<NoReflectionTools>());
  auto limits = Call(server, "GET", "/v1/office/limits");
  Expect(limits.at("limits").at("max_active_workers") == 2 &&
             limits.at("limits").at("max_open_goals") == 0 && limits.at("limit_overrides").empty(),
         "the limits without overrides are wrong: " + limits.dump());
  Call(server, "POST", "/v1/office/limits", {{"max_active_workers", 17}}, 400);
  Call(server, "POST", "/v1/office/limits", {{"max_open_goals", 0}}, 400);
  Call(server, "POST", "/v1/office/limits", {{"max_open_goals", "2"}}, 400);
  Call(server, "POST", "/v1/office/limits", {{"max_agents", 3}}, 400);
  limits = Call(server, "POST", "/v1/office/limits",
                {{"max_active_workers", 5}, {"max_open_goals", 2}});
  Expect(limits.at("limits").at("max_active_workers") == 5 &&
             limits.at("limits").at("max_open_goals") == 2 &&
             limits.at("limit_overrides") == json{{"max_active_workers", 5}, {"max_open_goals", 2}},
         "the overrides were not applied: " + limits.dump());
  // The same value again changes nothing and writes no event.
  Call(server, "POST", "/v1/office/limits", {{"max_active_workers", 5}});
  Expect(configured.WithOverrides(server.store().LimitOverrides()).max_active_workers == 5,
         "the scheduler does not get the worker override");
  const auto settings = Call(server, "GET", "/v1/office").at("settings");
  Expect(settings.at("limits").at("max_active_workers") == 5 &&
             settings.at("limit_overrides").at("max_open_goals") == 2,
         "the office state does not show the limits in use");

  Call(server, "POST", "/v1/office/goals", {{"text", "First"}}, 201);
  Call(server, "POST", "/v1/office/goals", {{"text", "Second"}}, 201);
  const auto full = Call(server, "POST", "/v1/office/goals", {{"text", "Third"}}, 429);
  Expect(full.at("error") == "office_queue_full", "the full queue gave the wrong error");
  Expect(server.store().OpenGoals() == 2, "the open goals are not counted");

  limits = Call(server, "POST", "/v1/office/limits", {{"max_open_goals", nullptr}});
  Expect(limits.at("limits").at("max_open_goals") == 0 &&
             limits.at("limit_overrides") == json{{"max_active_workers", 5}},
         "null did not remove the override: " + limits.dump());
  Call(server, "POST", "/v1/office/goals", {{"text", "Third"}}, 201);
  limits = Call(server, "POST", "/v1/office/limits", {{"max_active_workers", nullptr}});
  Expect(limits.at("limits").at("max_active_workers") == 2 && limits.at("limit_overrides").empty(),
         "the worker override was not removed");
  const auto log = Call(server, "GET", "/v1/office/log").at("log");
  Expect(std::count_if(log.begin(), log.end(),
                       [](const json& event) { return event.at("kind") == "limits"; }) == 3,
         "the log does not have the limit events");
  std::filesystem::remove(path);
}

// The roster routes of the office API.
void RosterRoutes() {
  const auto path = TempDb("roster-routes");
  naim::office::OfficeRuntimeConfig config;
  config.plane_name = "office-test";
  config.plane_runtime_token = kTestToken;
  config.db_path = path;
  config.office = TestConfig();
  config.office.roles.push_back(OfficeConfig::Role{"audit", "You check.", {}, 50, 1});
  config.office.agents = {{"", "Mia: cheerful."}};
  // The scheduler does not run: only the requests of the test change the
  // office.
  naim::office::OfficeServer server(std::move(config), std::make_unique<ScriptedModel>(),
                                    std::make_unique<NoReflectionTools>());
  server.store().ReconcileAgents();
  const auto audit_agents = [&] {
    std::vector<json> result;
    // Keep the state: a loop over a member of a temporary reads freed memory.
    const auto state = Call(server, "GET", "/v1/office");
    for (const auto& agent : state.at("agents")) {
      if (agent.at("role") == "audit") {
        result.push_back(agent);
      }
    }
    return result;
  };
  // The configured audit agent has no `office.agents` entry, so it has no
  // profile slot and its profile cannot change.
  const auto configured_audit = audit_agents();
  Expect(configured_audit.size() == 1 && configured_audit[0].at("slot").is_null(),
         "the configured audit agent is wrong: " + json(configured_audit).dump());
  const auto without_slot = configured_audit[0].at("id").get<std::string>();
  const auto conflict =
      Call(server, "POST", "/v1/office/agents/" + without_slot, {{"text", "x"}}, 409);
  Expect(conflict.at("error") == "agent_has_no_profile", "the conflict has the wrong error");

  Call(server, "POST", "/v1/office/agents", json::object(), 400);
  Call(server, "POST", "/v1/office/agents", {{"text", "  "}}, 400);
  Call(server, "POST", "/v1/office/agents", {{"text", "x"}, {"role", "writer"}}, 400);
  Call(server, "POST", "/v1/office/agents", {{"text", "x"}, {"overrides", "red"}}, 400);
  const auto added = Call(server, "POST", "/v1/office/agents",
                          {{"text", "Zoe: quiet."}, {"overrides", {{"name", "Zoe"}}}}, 201);
  Expect(added.at("slot") == OfficeStore::kFirstRuntimeSlot &&
             added.at("agent").at("slot") == OfficeStore::kFirstRuntimeSlot &&
             added.at("agent").at("home_role") == "universal" &&
             added.at("agent").at("overrides").at("name") == "Zoe",
         "the new agent is wrong: " + added.dump());
  const auto zoe = added.at("agent").at("id").get<std::string>();
  const auto audit =
      Call(server, "POST", "/v1/office/agents", {{"text", "Second auditor"}, {"role", "audit"}}, 201);
  // The role has two agents now and one profile. Which agent gets the
  // profile follows the order of the agents; the answer gives that agent.
  const auto second_slot = OfficeStore::kFirstRuntimeSlot + 1;
  const auto both = audit_agents();
  const auto with_profile = std::count_if(both.begin(), both.end(), [&](const json& agent) {
    return agent.at("slot") == second_slot && agent.at("profile_text") == "Second auditor";
  });
  Expect(audit.at("slot") == second_slot && audit.at("agent").at("slot") == second_slot &&
             audit.at("agent").at("role") == "audit" && both.size() == 2 && with_profile == 1,
         "the new audit agent is wrong: " + audit.dump() + " " + json(both).dump());

  const auto changed =
      Call(server, "POST", "/v1/office/agents/" + zoe, {{"text", "Zoe: calm."}});
  Expect(changed.at("agent").at("profile_text") == "Zoe: calm." &&
             changed.at("agent").at("overrides").at("name") == "Zoe",
         "the agent did not change: " + changed.dump());
  Call(server, "POST", "/v1/office/agents/" + zoe, json::object(), 400);
  Call(server, "POST", "/v1/office/agents/agent-none", {{"text", "x"}}, 404);

  const auto removed = Call(server, "POST", "/v1/office/agents/" + zoe + "/remove",
                            json::object());
  Expect(removed.at("removed") == true && removed.at("id") == zoe, "the removal answer is wrong");
  Call(server, "POST", "/v1/office/agents/" + zoe + "/remove", json::object(), 404);
  Call(server, "GET", "/v1/office/agents/" + zoe, nullptr, 404);
  const auto state = Call(server, "GET", "/v1/office");
  Expect(state.at("agents").size() == 3, "the office state has the wrong agents: " +
                                             state.at("agents").dump());

  // The roster has a maximum: the office refuses one agent more.
  const auto max_roster = static_cast<std::size_t>(OfficeStore::kMaxRosterAgents);
  for (std::size_t count = state.at("agents").size(); count < max_roster; ++count) {
    Call(server, "POST", "/v1/office/agents", {{"text", "Agent " + std::to_string(count)}}, 201);
  }
  const auto full = Call(server, "POST", "/v1/office/agents", {{"text", "One more"}}, 429);
  Expect(full.at("error") == "office_roster_full" &&
             server.store().Agents().size() == max_roster,
         "the full roster took one agent more: " + full.dump());
  Call(server, "POST", "/v1/office/agents/" + without_slot + "/remove", json::object());
  Call(server, "POST", "/v1/office/agents", {{"text", "One more"}}, 201);
  std::filesystem::remove(path);
}

// The time line: weekday, date, hours and minutes in UTC.
void TurnTimeLine() {
  using naim::office::OfficeTurnTime;
  Expect(OfficeTurnTime::Line(1797260699999) == "Current time: Monday 2026-12-14 15:04 UTC.",
         "wrong time line: " + OfficeTurnTime::Line(1797260699999));
  Expect(OfficeTurnTime::Line(0) == "Current time: Thursday 1970-01-01 00:00 UTC.",
         "wrong time line at the epoch: " + OfficeTurnTime::Line(0));
  Expect(OfficeTurnTime::Line().starts_with("Current time: ") &&
             OfficeTurnTime::Line().ends_with(" UTC."),
         "wrong time line now: " + OfficeTurnTime::Line());
}

// The action results in the prompt: a large old result does not hide the
// newest results, a long result shows its first part and the next offset, and
// the prompt keeps the newest turns.
void ActionResultsBudget() {
  using naim::office::OfficeAgentRunner;
  const auto action = [](const std::string& id, const json& result) {
    return json{{"id", id}, {"tool", "naim_skill_inspect"}, {"arguments", json::object()},
                {"state", "done"}, {"reason", ""}, {"result", result}};
  };
  const std::string large(16000, 'a');
  const std::string newest(9000, 'c');
  const auto actions =
      json::array({action("a-1", large), action("a-2", {{"skill", "b"}}), action("a-3", newest)});
  const auto shown = OfficeAgentRunner::ActionResults(actions);
  Expect(shown.size() == 3 && shown.at(0).at("id") == "a-1" && shown.at(2).at("id") == "a-3",
         "the actions are not in the order of creation");
  Expect(shown.at(1).at("result") == json{{"skill", "b"}} && !shown.at(1).contains("result_chars"),
         "a small result behind a large one was changed: " + shown.at(1).dump());
  Expect(shown.at(2).at("result").get<std::string>().size() ==
                 OfficeAgentRunner::kNewestResultChars &&
             shown.at(2).at("result_chars") == 9000 &&
             shown.at(2).at("next_offset") == OfficeAgentRunner::kNewestResultChars,
         "the newest result did not get its budget and its next part");
  Expect(shown.at(0).at("result").get<std::string>().size() <=
                 OfficeAgentRunner::kActionResultsChars - OfficeAgentRunner::kNewestResultChars &&
             shown.at(0).at("result_chars") == 16000,
         "the old result was not cut to the rest of the budget");

  json many = json::array();
  for (int index = 0; index < 6; ++index) {
    many.push_back(action("m-" + std::to_string(index), std::string(5000, 'x')));
  }
  const auto cut = OfficeAgentRunner::ActionResults(many);
  Expect(cut.at(0).at("result").get<std::string>().rfind("The result is omitted", 0) == 0 &&
             cut.at(0).at("next_offset") == 0 &&
             cut.at(5).at("result").get<std::string>().size() == 5000,
         "the oldest result was kept before the newest: " + cut.at(0).dump());
  Expect(cut.dump().size() < OfficeAgentRunner::kActionResultsChars + 2000,
         "the action results are over the budget");

  // A part that the agent read is not cut again and has no next part to read.
  const auto part = [](const std::string& id, int offset) {
    return json{{"id", id},
                {"tool", "naim_result_part"},
                {"arguments", {{"action_id", "s-1"}, {"offset", offset}}},
                {"state", "done"},
                {"reason", ""},
                {"result",
                 {{"ok", true},
                  {"action_id", "s-1"},
                  {"offset", offset},
                  {"result_chars", 30000},
                  {"next_offset", offset + 6000},
                  {"text", std::string(6000, 'p')}}}};
  };
  const auto parts =
      OfficeAgentRunner::ActionResults(json::array({part("p-1", 0), part("p-2", 6000)}));
  Expect(parts.at(1).at("result").at("text").get<std::string>().size() == 6000,
         "the newest part is not in full");
  Expect(parts.at(0).at("result").at("text") == OfficeAgentRunner::kOldPartText &&
             parts.at(0).at("result").at("offset") == 0 &&
             !parts.at(0).contains("next_offset") && !parts.at(0).contains("result_chars") &&
             !parts.at(0).at("result").contains("next_offset"),
         "an old part was offered for a new read: " + parts.at(0).dump());

  // The prompt keeps the newest turns.
  json history = json::array();
  for (int index = 0; index < 40; ++index) {
    history.push_back({{"thought", "turn " + std::to_string(index) + std::string(500, '.')}});
  }
  const auto turns = OfficeAgentRunner::RecentTurns(history);
  Expect(!turns.empty() && turns.size() < history.size() && turns.back() == history.back() &&
             turns.dump().size() <= OfficeAgentRunner::kHistoryChars,
         "the prompt did not keep the newest turns");

  // The store keeps the full result; the list and the event get a short copy.
  const auto path = TempDb("action-results");
  {
    const auto config = OfficeConfig::FromJson(
        json{{"roles", json::array({{{"name", "researcher"}, {"prompt", "You find."}}})}},
        {"infer"});
    OfficeStore store(path);
    store.SyncRoles(config.CatalogRoles());
    store.CreateGoal("Find facts", "maglev", nullptr,
                     json::array({{{"key", "facts"}, {"title", "Facts"}, {"goal", "Find facts"},
                                   {"role", "researcher"}}}));
    store.RefreshTasks();
    const auto lease = store.LeaseNextTask(4, 30);
    Expect(lease.has_value(), "the task was not leased");
    const auto created =
        store.CreateAction(lease->task, lease->agent.at("id").get<std::string>(), "web_read",
                           "read", json::object(), "approved", "", "");
    const auto id = created.at("id").get<std::string>();
    const std::string body(40000, 'r');
    Expect(store.CompleteAction(id, true, {{"text", body}}, "app"), "the action did not complete");
    Expect(store.Action(id)->at("result").at("text") == body,
           "the store did not keep the full result");
    Expect(store.Actions("", 10).at(0).at("result").get<std::string>().size() <=
               OfficeStore::kMaxEventResultChars + 3,
           "the action list gave the full result");

    // A part read does not count in the turn budget, up to kMaxPartTurns.
    const auto task_id = lease->task.at("id").get<std::string>();
    for (int index = 0; index < OfficeStore::kMaxPartTurns + 2; ++index) {
      Expect(store.RecordTurn(task_id, lease->lease_id, {{"thought", "part"}}, true),
             "the part turn was not recorded");
    }
    Expect(store.RecordTurn(task_id, lease->lease_id, {{"thought", "next"}}),
           "the turn was not recorded");
    Expect(store.Task(task_id)->at("turns") == 3 &&
               store.Task(task_id)->at("part_turns") == OfficeStore::kMaxPartTurns,
           "the part turns are counted wrong: " + store.Task(task_id)->dump().substr(0, 300));
  }
  std::filesystem::remove(path);
}
// The office removes old ended goals with their records, and keeps the open
// goals and the newest goal of each origin.
void PruneEndedGoals() {
  const auto path = TempDb("prune");
  const auto config = TestConfig();
  OfficeStore store(path);
  store.SyncRoles(config.CatalogRoles());
  store.RecoverAfterRestart();
  const auto add_goal = [&](const std::string& origin) {
    const auto id = store.CreateGoal("Goal of " + origin, origin).at("id").get<std::string>();
    store.AddTasks(id, json::array({{{"key", "a"}, {"title", "A"}, {"goal", "a"},
                                     {"role", "writer"}}}));
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    return id;
  };
  const auto old_ended = add_goal("sampleapp");
  const auto old_task = TaskId(store, old_ended, "a");
  const auto lease = store.LeaseNextTask(4, 30);
  Expect(lease && lease->task.at("id") == old_task, "the task of the old goal was not leased");
  store.CreateAction(lease->task, lease->agent.at("id").get<std::string>(), "signal_history",
                     "read", {{"id", "e-1"}}, "approved", "", "automatic read");
  Expect(store.CancelGoal(old_ended), "the old goal was not cancelled");
  const auto second_ended = add_goal("sampleapp");
  Expect(store.CancelGoal(second_ended), "the second goal was not cancelled");
  const auto other_open = add_goal("api");
  const auto old_open = add_goal("sampleapp");
  std::this_thread::sleep_for(std::chrono::milliseconds(5));

  Expect(store.PruneEndedGoals(60000, 10) == 0, "a new ended goal was removed");
  Expect(store.PruneEndedGoals(1, 10) == 2, "the old ended goals were not removed");
  Expect(!store.Goal(old_ended) && !store.Task(old_task), "the old goal kept its records");
  Expect(store.Actions("", 10).empty(), "the old goal kept its action");
  Expect(!store.Goal(second_ended) && store.Goal(other_open) && store.Goal(old_open),
         "the second ended goal stayed or an open goal was removed");
  Expect(store.PruneEndedGoals(1, 10) == 0, "a goal was removed twice");
  Expect(store.CancelGoal(old_open), "the open goal was not cancelled");
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  Expect(store.PruneEndedGoals(1, 10) == 0, "the newest goal of an origin was removed");
  Expect(store.LastGoalOfOrigin("sampleapp")->at("id") == old_open,
         "the newest goal of the origin changed");
  std::filesystem::remove(path);
}
}  // namespace

// Stage 6: the office reports a gap when a client resumes after events
// that it removed, and it records the decider that the controller sends.
void EventGapAndDecider() {
  const auto path = TempDb("gap");
  {
    naim::office::OfficeRuntimeConfig config;
    config.plane_name = "office-test";
    config.plane_runtime_token = kTestToken;
    config.db_path = path;
    config.office = TestConfig();
    naim::office::OfficeServer server(std::move(config), std::make_unique<ScriptedModel>(),
                                      std::make_unique<NoReflectionTools>());
    const auto goal = Call(server, "POST", "/v1/office/goals",
                           {{"text", "Gap goal"}, {"owner", "owner-1"}, {"origin_ref", "ref-1"}},
                           201);
    Expect(goal.at("owner") == "owner-1" && goal.at("origin_ref") == "ref-1",
           "the API did not keep the client fields");
    const auto goal_id = goal.at("id").get<std::string>();
    auto approval = server.store().CreateApproval("role", "auditor", goal_id, "New role", "");
    server.store().CreateApproval("role", "writer", goal_id, "Second role", "");
    {
      OfficeDatabase db(path);
      db.Exec("DELETE FROM events WHERE seq <= 1");
    }
    const auto gap = Call(server, "GET", "/v1/office/events?after=0");
    Expect(!gap.contains("gap"), "a new client got a gap");
    const auto kept = Call(server, "GET", "/v1/office/events?after=1");
    Expect(!kept.contains("gap"), "a client after the removed event got a gap");
    {
      OfficeDatabase db(path);
      db.Exec("DELETE FROM events WHERE seq <= 2");
    }
    const auto lost = Call(server, "GET", "/v1/office/events?after=1");
    Expect(lost.value("gap", false) && lost.at("oldest_seq") == 3,
           "a client that lost events got no gap");
    const auto decided =
        Call(server, "POST", "/v1/office/approvals/" + approval.at("id").get<std::string>(),
             {{"decision", "reject"}, {"decided_by", "service:sa-1"}});
    Expect(decided.at("decided_by") == "service:sa-1" && decided.at("state") == "rejected",
           "the office did not record the decider");
    Expect(Call(server, "GET", "/v1/office/goals/" + goal_id).at("state") == "planning",
           "a planning goal changed its state for a role approval");
    Call(server, "POST", "/v1/office/goals/" + goal_id + "/cancel", json::object());
    Expect(Call(server, "GET", "/v1/office/goals/" + goal_id).at("cancel_reason") == "user",
           "the API cancel did not keep its reason");
  }
  std::filesystem::remove(path);
}

int office_runtime_tests() {
  LeasesAndRestart();
  AppTasksAndPriority();
  GoalListIndexes();
  ToolWaitAndOldGoals();
  FixedRoleAgents();
  UniversalAgentsAndProfiles();
  MessagesAndLoops();
  EffectRules();
  AssessorVerdicts();
  DangerousRulesAndInbox();
  ApprovalWaitAndExpiry();
  EventGapAndDecider();
  FullCycle();
  GoalTasksAndResultSchema();
  GoalCards();
  RuntimeRoster();
  RosterRemovalLeases();
  RosterFixedRole();
  RosterFixedRoleSeed();
  RosterSchemaMigration();
  RosterLimits();
  RosterRoutes();
  ActionResultsBudget();
  TurnTimeLine();
  PruneEndedGoals();
  std::cout << "Office runtime: leases, restart, application tasks, universal agents and "
               "profiles, goal cards, mailboxes, loop detection, effect rules, the orchestrator "
               "cycle, given goal tasks, result schemas, the runtime roster, limits and the "
               "action result parts passed\n";
  return 0;
}
