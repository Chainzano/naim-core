#include "naim/runtime/office/office_server.h"

#include <algorithm>
#include <csignal>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <thread>

#include "naim/http/controller_http_server_support.h"
#include "naim/http/controller_network_manager.h"
#include "naim/runtime/runtime_status.h"
#include "naim/state/plane_runtime_token.h"
#include "naim/runtime/office/office_api_error.h"
#include "naim/runtime/office/office_reflection_catalog.h"
#include "naim/runtime/office/office_result_schema.h"
#include "naim/runtime/office/office_roster_request.h"

namespace naim::office {

namespace {

using nlohmann::json;

constexpr std::size_t kMaxGoalChars = 64000;
// owner and origin_ref of a goal, decided_by of an approval.
constexpr std::size_t kMaxClientRefChars = 128;
constexpr int kMaxEventWaitMs = 25000;
// The office writes its summary into the runtime status file at this interval.
constexpr auto kStatusRefreshInterval = std::chrono::seconds(15);

std::atomic<bool>* g_stop_requested = nullptr;

void SignalHandler(int) {
  if (g_stop_requested != nullptr) {
    g_stop_requested->store(true);
  }
}

std::string RequiredText(const json& body, const char* field, std::size_t limit) {
  if (!body.is_object() || !body.contains(field) || !body.at(field).is_string() ||
      body.at(field).get_ref<const std::string&>().empty()) {
    throw OfficeApiError(400, "invalid_request", std::string(field) + " must be a text");
  }
  const auto& text = body.at(field).get_ref<const std::string&>();
  if (text.size() > limit) {
    throw OfficeApiError(400, "invalid_request",
                         std::string(field) + " is longer than " + std::to_string(limit));
  }
  return text;
}

// An optional text field: empty when the field is not there.
std::string OptionalText(const json& body, const char* field, std::size_t limit) {
  if (!body.is_object() || !body.contains(field) || body.at(field).is_null()) {
    return {};
  }
  if (!body.at(field).is_string()) {
    throw OfficeApiError(400, "invalid_request", std::string(field) + " must be a text");
  }
  const auto& text = body.at(field).get_ref<const std::string&>();
  if (text.size() > limit) {
    throw OfficeApiError(400, "invalid_request",
                         std::string(field) + " is longer than " + std::to_string(limit));
  }
  return text;
}

}  // namespace

OfficeServer::OfficeServer(OfficeRuntimeConfig config, std::unique_ptr<OfficeModel> model,
                           std::unique_ptr<OfficeReflectionTools> reflection_tools)
    : config_(std::move(config)),
      model_(std::move(model)),
      reflection_tools_(std::move(reflection_tools)),
      store_(config_.db_path),
      scheduler_(store_, *model_, *reflection_tools_, config_.office, config_.plane_name) {
  store_.SyncRoles(config_.office.CatalogRoles());
  store_.SyncProfiles(config_.office.agents);
  store_.RecoverAfterRestart();
}

OfficeServer::~OfficeServer() {
  RequestStop();
  scheduler_.Stop();
}

int OfficeServer::Run() {
  std::filesystem::create_directories(config_.status_path.parent_path());
  WriteRuntimeStatus("starting", false);
  SetReadyFile(false);
  g_stop_requested = &stop_requested_;
  std::signal(SIGINT, SignalHandler);
  std::signal(SIGTERM, SignalHandler);
  scheduler_.Start();
  listen_fd_ = naim::controller::ControllerNetworkManager::CreateListenSocket(config_.listen_host,
                                                                             config_.port);
  WriteRuntimeStatus("running", true);
  SetReadyFile(true);
  // A signal sets the flag; this thread closes the socket so accept returns.
  // It also refreshes the summary in the runtime status file.
  std::thread stop_watch([this] {
    auto next_status = std::chrono::steady_clock::now() + kStatusRefreshInterval;
    while (!stop_requested_.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      if (std::chrono::steady_clock::now() < next_status) {
        continue;
      }
      next_status = std::chrono::steady_clock::now() + kStatusRefreshInterval;
      try {
        WriteRuntimeStatus("running", true);
      } catch (const std::exception& error) {
        std::cerr << "[naim-office] runtime status refresh failed: " << error.what() << "\n";
      }
    }
    naim::controller::ControllerNetworkManager::ShutdownAndCloseSocket(listen_fd_);
  });
  try {
    AcceptLoop();
  } catch (const std::exception& error) {
    std::cerr << "[naim-office] accept loop stopped: " << error.what() << "\n";
  }
  stop_requested_ = true;
  stop_watch.join();
  listen_fd_ = naim::platform::kInvalidSocket;
  WriteRuntimeStatus("stopped", false);
  SetReadyFile(false);
  scheduler_.Stop();
  return 0;
}

void OfficeServer::RequestStop() { stop_requested_ = true; }

void OfficeServer::AcceptLoop() {
  while (!stop_requested_.load()) {
    const auto client_fd = accept(listen_fd_, nullptr, nullptr);
    if (!naim::platform::IsSocketValid(client_fd)) {
      if (stop_requested_.load() || naim::platform::LastSocketErrorWasInterrupted()) {
        continue;
      }
      throw std::runtime_error("accept failed: " +
                               naim::controller::ControllerNetworkManager::SocketErrorMessage());
    }
    if (!connection_limiter_.TryAcquire()) {
      naim::controller::ControllerNetworkManager::SendHttpResponse(
          client_fd, Json(503, {{"error", "connection_limit_reached"},
                                {"message", "too many concurrent connections"}}));
      naim::controller::ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
      continue;
    }
    std::thread([this, client_fd]() {
      naim::core::ActiveConnectionScope connection_scope(&connection_limiter_);
      HandleClient(client_fd);
    }).detach();
  }
}

void OfficeServer::HandleClient(naim::platform::SocketHandle client_fd) {
  const auto read_result = naim::core::ReadBoundedHttpRequest(
      client_fd, naim::core::BoundedHttpReadLimits{}, [](const std::string& request_data) {
        return naim::controller::ControllerHttpServerSupport::ExpectedRequestBytes(request_data);
      });
  if (read_result.status == naim::core::BoundedHttpReadStatus::complete) {
    HttpResponse response;
    try {
      response = HandleRequest(
          naim::controller::ControllerHttpServerSupport::ParseHttpRequest(read_result.request_data));
    } catch (const std::exception& error) {
      response = Json(500, {{"error", "internal_error"}, {"message", error.what()}});
    }
    naim::controller::ControllerNetworkManager::SendHttpResponse(client_fd, response);
  } else if (const int status = naim::core::BoundedHttpReadStatusCode(read_result.status);
             status != 0) {
    naim::controller::ControllerNetworkManager::SendHttpResponse(
        client_fd,
        Json(status, {{"error", "invalid_http_request"}, {"message", read_result.message}}));
  }
  naim::controller::ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
}

HttpResponse OfficeServer::HandleRequest(const HttpRequest& request) {
  try {
    const auto parts = SplitPath(request.path);
    if (parts.size() == 1 && parts[0] == "health" && request.method == "GET") {
      return Json(200, {{"ok", true}, {"ready", true}});
    }
    if (parts.size() < 2 || parts[0] != "v1" || parts[1] != "office") {
      throw OfficeApiError(404, "not_found", "route not found");
    }
    // The published port is open on the node. Only the controller and hostd
    // know the plane runtime token.
    const auto authorization =
        naim::controller::ControllerHttpServerSupport::FindHeaderString(request, "authorization");
    if (!authorization.has_value() || !authorization->starts_with("Bearer ") ||
        !naim::PlaneRuntimeTokenMatches(std::string_view(*authorization).substr(7),
                                        config_.plane_runtime_token)) {
      throw OfficeApiError(401, "unauthorized", "the plane runtime token is required");
    }
    if (request.method == "GET") {
      return HandleGet(parts, request);
    }
    if (request.method == "POST") {
      auto response = HandlePost(parts, request);
      scheduler_.Wake();
      return response;
    }
    throw OfficeApiError(405, "method_not_allowed", "method not allowed");
  } catch (const OfficeApiError& error) {
    return Json(error.status(), {{"error", error.code()}, {"message", error.message()}});
  } catch (const std::invalid_argument& error) {
    return Json(400, {{"error", "invalid_request"}, {"message", error.what()}});
  }
}

HttpResponse OfficeServer::HandleGet(const std::vector<std::string>& parts,
                                     const HttpRequest& request) {
  if (parts.size() == 2) {
    return Json(200, State());
  }
  const auto& section = parts[2];
  if (parts.size() == 3 && section == "events") {
    std::int64_t after = 0;
    if (const auto found = request.query_params.find("after");
        found != request.query_params.end() && !found->second.empty()) {
      try {
        after = std::stoll(found->second);
      } catch (const std::exception&) {
        throw OfficeApiError(400, "invalid_request", "after must be a number");
      }
    }
    const int wait_ms = QueryInt(request, "wait_ms", 0, 0, kMaxEventWaitMs);
    const int limit = QueryInt(request, "limit", 200, 1, 1000);
    auto events = store_.Events(after, limit);
    if (events.empty() && wait_ms > 0) {
      store_.WaitForEvents(after, wait_ms);
      events = store_.Events(after, limit);
    }
    const auto last = events.empty() ? after : events.back().at("seq").get<std::int64_t>();
    json result{{"events", events}, {"last_seq", last}};
    // Events after `after` were removed (the office keeps about 20000): the
    // client must read the state again.
    if (const auto first = store_.FirstSeq(); after > 0 && first > after + 1) {
      result["gap"] = true;
      result["oldest_seq"] = first;
    }
    return Json(200, result);
  }
  if (parts.size() == 3 && section == "log") {
    return Json(200, {{"log", store_.Log(QueryInt(request, "limit", 200, 1, 2000))}});
  }
  if (parts.size() == 3 && section == "goals") {
    return Json(200, {{"goals", store_.Goals(QueryInt(request, "limit", 50, 1, 500))}});
  }
  if (parts.size() == 4 && section == "goals") {
    const auto goal = store_.Goal(parts[3]);
    if (!goal) {
      throw OfficeApiError(404, "goal_not_found", "goal not found");
    }
    return Json(200, *goal);
  }
  if (parts.size() == 4 && section == "agents") {
    const auto agent = store_.Agent(parts[3]);
    if (!agent) {
      throw OfficeApiError(404, "agent_not_found", "agent not found");
    }
    return Json(200, *agent);
  }
  if (parts.size() == 3 && section == "approvals") {
    const auto all = request.query_params.find("all");
    return Json(200, {{"approvals", store_.Approvals(all == request.query_params.end() ||
                                                     all->second != "1")}});
  }
  if (parts.size() == 3 && section == "actions") {
    const auto state = request.query_params.find("state");
    return Json(200, {{"actions",
                       store_.Actions(state != request.query_params.end() ? state->second
                                                                          : std::string(),
                                      QueryInt(request, "limit", 100, 1, 500))}});
  }
  if (parts.size() == 3 && section == "roles") {
    return Json(200, {{"roles", store_.Roles()}});
  }
  if (parts.size() == 3 && section == "limits") {
    return Json(200, LimitsState());
  }
  if (parts.size() == 4 && section == "tasks") {
    const auto task =
        store_.WaitAppTask(parts[3], QueryInt(request, "wait_ms", 0, 0, kMaxEventWaitMs));
    if (!task) {
      throw OfficeApiError(404, "task_not_found", "application task not found");
    }
    return Json(200, *task);
  }
  throw OfficeApiError(404, "not_found", "route not found");
}

json OfficeServer::GoalTasks(const json& body) {
  json tasks = json::array();
  if (!body.contains("tasks") || body.at("tasks").is_null()) {
    return tasks;
  }
  const auto& given = body.at("tasks");
  const auto max_tasks = config_.office.limits.max_tasks_per_goal;
  if (!given.is_array() || given.empty() || static_cast<int>(given.size()) > max_tasks) {
    throw OfficeApiError(400, "invalid_request",
                         "tasks must be a list of 1 to " + std::to_string(max_tasks) + " tasks");
  }
  std::set<std::string> roles;
  for (const auto& role : store_.Roles()) {
    if (role.value("approved", 0) > 0) {
      roles.insert(role.at("name").get<std::string>());
    }
  }
  // A task can depend only on the tasks before it, so the tasks have no loop.
  std::set<std::string> keys;
  for (const auto& task : given) {
    if (!task.is_object()) {
      throw OfficeApiError(400, "invalid_request", "each task must be an object");
    }
    const auto key = RequiredText(task, "key", 48);
    const auto role = RequiredText(task, "role", 48);
    if (keys.contains(key)) {
      throw OfficeApiError(400, "invalid_request", "task keys must be unique: " + key);
    }
    if (!roles.contains(role)) {
      throw OfficeApiError(400, "invalid_request", "the role of a task is not approved: " + role);
    }
    const auto depends_on = task.value("depends_on", json::array());
    if (!depends_on.is_array()) {
      throw OfficeApiError(400, "invalid_request", "depends_on must be a list");
    }
    for (const auto& dependency : depends_on) {
      if (!dependency.is_string() || !keys.contains(dependency.get<std::string>())) {
        throw OfficeApiError(400, "invalid_request",
                             "a task can depend only on the tasks before it: " + key);
      }
    }
    keys.insert(key);
    tasks.push_back(
        {{"key", key},
         {"title", task.contains("title") ? RequiredText(task, "title", 200) : key},
         {"goal", RequiredText(task, "goal", kMaxGoalChars)},
         {"acceptance",
          task.contains("acceptance") ? RequiredText(task, "acceptance", kMaxGoalChars) : ""},
         {"role", role},
         {"depends_on", depends_on}});
  }
  return tasks;
}

json OfficeServer::GoalResultSchema(const json& body) {
  if (!body.contains("result_schema") || body.at("result_schema").is_null()) {
    return nullptr;
  }
  const auto& schema = body.at("result_schema");
  if (schema.dump().size() > OfficeResultSchema::kMaxSchemaChars) {
    throw OfficeApiError(400, "invalid_request",
                         "result_schema is longer than " +
                             std::to_string(OfficeResultSchema::kMaxSchemaChars));
  }
  try {
    [[maybe_unused]] const OfficeResultSchema check(schema);
  } catch (const std::invalid_argument& error) {
    throw OfficeApiError(400, "invalid_result_schema", error.what());
  }
  return schema;
}

HttpResponse OfficeServer::HandlePost(const std::vector<std::string>& parts,
                                      const HttpRequest& request) {
  const auto body = ParseJsonBody(request);
  const auto section = parts.size() > 2 ? parts[2] : std::string();
  if (parts.size() == 3 && section == "goals") {
    auto origin = body.value("origin", std::string("api"));
    // The reflection origins belong to the office: their goals have their own
    // age limit.
    if (origin.empty() || origin.size() > 64 ||
        origin.starts_with(OfficeReflectionCatalog::kGoalOriginPrefix)) {
      origin = "api";
    }
    const auto text = RequiredText(body, "text", kMaxGoalChars);
    const auto owner = OptionalText(body, "owner", kMaxClientRefChars);
    const auto origin_ref = OptionalText(body, "origin_ref", kMaxClientRefChars);
    const auto result_schema = GoalResultSchema(body);
    const auto tasks = GoalTasks(body);
    // A soft limit: the count and the new goal are not one transaction, so
    // two parallel requests can pass it by one goal.
    const auto max_open_goals = EffectiveLimits().max_open_goals;
    if (max_open_goals > 0 && store_.OpenGoals() >= max_open_goals) {
      throw OfficeApiError(429, "office_queue_full",
                           "the office has " + std::to_string(max_open_goals) +
                               " open goals; wait until a goal ends");
    }
    return Json(201, store_.CreateGoal(text, origin, result_schema, tasks, owner, origin_ref));
  }
  if (parts.size() == 3 && section == "agents") {
    const auto added = store_.AddAgent(OfficeRosterRequest::ForNewAgent(body));
    if (!added) {
      throw OfficeApiError(429, "office_roster_full",
                           "the office has " + std::to_string(OfficeStore::kMaxRosterAgents) +
                               " agents; remove an agent first");
    }
    return Json(201, {{"agent", added->at("agent")}, {"slot", added->at("slot")}});
  }
  if (parts.size() == 4 && section == "agents") {
    const auto change = OfficeRosterRequest::ForChange(body);
    std::optional<json> agent;
    try {
      agent = store_.UpdateAgent(parts[3], change);
    } catch (const std::invalid_argument& error) {
      throw OfficeApiError(409, "agent_has_no_profile", error.what());
    }
    if (!agent) {
      throw OfficeApiError(404, "agent_not_found", "agent not found");
    }
    return Json(200, {{"agent", *agent}});
  }
  if (parts.size() == 5 && section == "agents" && parts[4] == "remove") {
    if (!store_.RemoveAgent(parts[3])) {
      throw OfficeApiError(404, "agent_not_found", "agent not found");
    }
    return Json(200, {{"removed", true}, {"id", parts[3]}});
  }
  if (parts.size() == 3 && section == "limits") {
    store_.SetLimitOverrides(body);
    return Json(200, LimitsState());
  }
  if (parts.size() == 5 && section == "goals" && parts[4] == "answer") {
    if (!store_.AnswerGoal(parts[3], RequiredText(body, "text", kMaxGoalChars))) {
      throw OfficeApiError(409, "goal_not_waiting", "the goal does not wait for an answer");
    }
    return Json(200, *store_.Goal(parts[3]));
  }
  if (parts.size() == 5 && section == "goals" && parts[4] == "cancel") {
    if (!store_.CancelGoal(parts[3], "user")) {
      throw OfficeApiError(409, "goal_not_active", "the goal is not active");
    }
    return Json(200, *store_.Goal(parts[3]));
  }
  if (parts.size() == 4 && section == "approvals") {
    // The controller writes decided_by from the checked credential; it
    // replaces a value of the client.
    const auto approval =
        store_.DecideApproval(parts[3], RequiredText(body, "decision", 16),
                              OptionalText(body, "decided_by", kMaxClientRefChars));
    if (approval.is_null()) {
      throw OfficeApiError(409, "approval_not_pending", "the approval is not pending");
    }
    return Json(200, approval);
  }
  if (parts.size() == 5 && section == "actions" && parts[4] == "result") {
    if (!body.contains("ok") || !body.at("ok").is_boolean()) {
      throw OfficeApiError(400, "invalid_request", "ok must be a boolean");
    }
    // The office runs its built-in actions itself; an application cannot
    // complete them.
    if (!store_.CompleteAction(parts[3], body.at("ok").get<bool>(),
                               body.value("result", json(nullptr)), "app")) {
      throw OfficeApiError(409, "action_not_approved",
                           "the action does not wait for a result of an application");
    }
    return Json(200, *store_.Action(parts[3]));
  }
  if (parts.size() == 3 && section == "tasks") {
    auto origin = body.value("origin", std::string("api"));
    if (origin.empty() || origin.size() > 64) {
      origin = "api";
    }
    return Json(201, store_.CreateAppTask(RequiredText(body, "role", 48),
                                          RequiredText(body, "title", 200), origin));
  }
  if (parts.size() == 5 && section == "tasks" && parts[4] == "renew") {
    const auto task = store_.Task(parts[3]);
    if (!task || task->at("kind") != "app" ||
        !store_.RenewLease(parts[3], RequiredText(body, "lease_id", 64),
                           config_.office.limits.lease_seconds)) {
      throw OfficeApiError(409, "lease_lost", "the application does not hold the lease");
    }
    return Json(200, *store_.WaitAppTask(parts[3], 0));
  }
  if (parts.size() == 5 && section == "tasks" && parts[4] == "finish") {
    if (!body.contains("ok") || !body.at("ok").is_boolean()) {
      throw OfficeApiError(400, "invalid_request", "ok must be a boolean");
    }
    const auto reason = body.value("reason", std::string());
    if (!store_.FinishAppTask(parts[3], RequiredText(body, "lease_id", 64),
                              body.at("ok").get<bool>(), reason)) {
      throw OfficeApiError(409, "lease_lost", "the application does not hold the lease");
    }
    return Json(200, *store_.WaitAppTask(parts[3], 0));
  }
  if (parts.size() == 5 && section == "tasks" && parts[4] == "cancel") {
    if (!store_.CancelAppTask(parts[3])) {
      throw OfficeApiError(409, "task_not_active", "the application task is not active");
    }
    return Json(200, *store_.WaitAppTask(parts[3], 0));
  }
  throw OfficeApiError(404, "not_found", "route not found");
}

json OfficeServer::Rooms(const json& agents, const json& orchestrator) const {
  static const std::map<std::string, std::string> kModuleNames{
      {"infer", "Infer"},           {"knowledge", "Knowledge Vault"}, {"skills", "Skills"},
      {"webgateway", "WebGateway"}, {"voice", "Voice"},               {"interaction", "Interaction"}};
  json rooms = json::array();
  const auto add = [&](const std::string& id, const std::string& name, const std::string& kind) {
    json occupants = json::array();
    for (const auto& agent : agents) {
      if (agent.at("room") == id) {
        occupants.push_back(agent.at("id"));
      }
    }
    if (orchestrator.value("room", std::string()) == id) {
      occupants.push_back("orchestrator");
    }
    rooms.push_back({{"id", id}, {"name", name}, {"kind", kind}, {"occupants", occupants}});
  };
  add("orchestrator", "Orchestrator office", "office");
  add("task-board", "Task board", "office");
  add("infer", "Infer", "module");
  for (const auto& module : config_.office.modules) {
    const auto name = kModuleNames.find(module);
    if (module != "infer" && name != kModuleNames.end()) {
      add(module, name->second, "module");
    }
  }
  for (const auto& room : config_.office.rooms) {
    add("room:" + room.name, room.name, "plane");
  }
  for (const auto& agent : agents) {
    const auto id = agent.at("id").get<std::string>();
    add("agent:" + id, id, "agent");
  }
  return rooms;
}

json OfficeServer::State() {
  const auto agents = store_.Agents();
  const auto orchestrator = store_.Orchestrator();
  const auto goals = store_.Goals(20);
  json tasks = json::array();
  for (const auto& goal : goals) {
    const auto state = goal.at("state").get<std::string>();
    if (state == "done" || state == "failed" || state == "cancelled") {
      continue;
    }
    const auto full = store_.Goal(goal.at("id").get<std::string>());
    if (!full) {
      continue;
    }
    for (auto task : full->at("tasks")) {
      task.erase("history");
      tasks.push_back(std::move(task));
    }
  }
  for (auto task : store_.AppTasks()) {
    tasks.push_back(std::move(task));
  }
  // A lease id lets its holder renew and finish the task. Readers of the state,
  // such as the plane role keys, must not get it.
  for (auto& task : tasks) {
    task.erase("lease_id");
  }
  // The settings show the limits in use: the runtime overrides applied.
  auto settings = config_.office.ToJson();
  const auto limits = LimitsState();
  settings["limits"] = limits.at("limits");
  settings["limit_overrides"] = limits.at("limit_overrides");
  return {{"plane", config_.plane_name},
          {"instance", config_.instance_name},
          {"settings", settings},
          {"roles", store_.Roles()},
          {"agents", agents},
          {"orchestrator", orchestrator},
          {"rooms", Rooms(agents, orchestrator)},
          {"goals", goals},
          {"tasks", tasks},
          {"task_counts", store_.TaskCounts()},
          {"approvals", store_.Approvals(true)},
          {"active_workers", scheduler_.ActiveWorkers()},
          {"last_seq", store_.LastSeq()}};
}

OfficeConfig::Limits OfficeServer::EffectiveLimits() {
  return config_.office.limits.WithOverrides(store_.LimitOverrides());
}

json OfficeServer::LimitsState() {
  const auto overrides = store_.LimitOverrides();
  return {{"limits", config_.office.limits.WithOverrides(overrides).ToJson()},
          {"limit_overrides", overrides}};
}

std::vector<std::string> OfficeServer::SplitPath(const std::string& path) {
  std::vector<std::string> parts;
  const auto route = path.substr(0, path.find('?'));
  std::size_t start = 0;
  while (start < route.size()) {
    while (start < route.size() && route[start] == '/') {
      ++start;
    }
    if (start >= route.size()) {
      break;
    }
    const auto end = route.find('/', start);
    parts.push_back(route.substr(start, end == std::string::npos ? std::string::npos : end - start));
    if (end == std::string::npos) {
      break;
    }
    start = end + 1;
  }
  return parts;
}

json OfficeServer::ParseJsonBody(const HttpRequest& request) {
  if (request.body.empty()) {
    return json::object();
  }
  auto payload = json::parse(request.body, nullptr, false);
  if (payload.is_discarded() || !payload.is_object()) {
    throw OfficeApiError(400, "invalid_json", "the body must be a JSON object");
  }
  return payload;
}

int OfficeServer::QueryInt(const HttpRequest& request, const std::string& name, int fallback,
                           int min, int max) {
  const auto found = request.query_params.find(name);
  if (found == request.query_params.end() || found->second.empty()) {
    return fallback;
  }
  try {
    return std::clamp(std::stoi(found->second), min, max);
  } catch (const std::exception&) {
    throw OfficeApiError(400, "invalid_request", name + " must be a number");
  }
}

HttpResponse OfficeServer::Json(int status_code, const json& payload) {
  HttpResponse response;
  response.status_code = status_code;
  response.content_type = "application/json";
  response.body = payload.dump();
  return response;
}

void OfficeServer::WriteRuntimeStatus(const std::string& phase, bool ready) {
  naim::RuntimeStatus status;
  status.plane_name = config_.plane_name;
  status.control_root = config_.control_root;
  status.controller_url = config_.controller_url;
  status.instance_name = config_.instance_name;
  status.instance_role = "office";
  status.node_name = config_.node_name;
  status.runtime_backend = "sqlite-http";
  status.runtime_phase = phase;
  status.started_at = std::to_string(OfficeStore::NowMs());
  status.last_activity_at = status.started_at;
  status.ready = ready;
  status.active_model_ready = true;
  status.gateway_plan_ready = false;
  status.inference_ready = ready;
  status.gateway_ready = false;
  status.launch_ready = ready;
  if (ready) {
    status.office = store_.Summary(&config_.office);
  }
  SaveRuntimeStatusJson(status, config_.status_path.string());
}

void OfficeServer::SetReadyFile(bool ready) const {
  if (ready) {
    std::filesystem::create_directories(config_.ready_path.parent_path());
    std::ofstream output(config_.ready_path);
    output << "ready\n";
    return;
  }
  std::error_code error;
  std::filesystem::remove(config_.ready_path, error);
}

}  // namespace naim::office
