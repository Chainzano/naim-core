// Characterization of the knowledge and office proxy routes.
//
// The suite sends a fixed sequence of requests through ControllerHttpRouter
// with the production route handlers. A fake hostd and a fake local office
// answer as the runtimes and record each request that reaches them.
//
// 1. Header rules: each client request carries forged controller headers. No
//    forged value may reach a runtime. Only the checks of the controller set
//    the protected scopes and the client sync context.
// 2. Golden file: the requests that reach the runtimes and the responses must
//    be equal to runtime_proxy_characterization.golden.json next to this file.
//    To write the golden file again, set NAIM_RUNTIME_PROXY_GOLDEN_UPDATE=1.
//    Do this only when a change of the API behavior is intended.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "default_settings.h"
#include "naim/api/http/controller_http_route_handlers.h"
#include "naim/api/http/controller_http_router.h"
#include "naim/api/interaction/interaction_http_service.h"
#include "naim/api/interaction/interaction_http_support.h"
#include "naim/api/knowledge/knowledge_vault_http_service.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/knowledge/knowledge_vault_service.h"
#include "naim/control/knowledge/knowledge_vault_service_repository.h"
#include "naim/api/server/controller_component_factory.h"
#include "naim/core/platform_compat.h"
#include "naim/http/controller_http_server_support.h"
#include "naim/http/controller_request_context.h"
#include "naim/http/http_message_support.h"
#include "naim/knowledge/knowledge_types.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/desired_state_v2_validator.h"
#include "naim/state/sqlite_store.h"

namespace fs = std::filesystem;

namespace {

using nlohmann::json;
using naim::HttpRequest;
using naim::HttpResponse;
using naim::controller::AuthSupportService;
using naim::controller::ControllerHttpServerSupport;
using naim::controller::ControllerTimeSupport;
using naim::controller::InteractionHttpService;
using naim::controller::InteractionHttpSupport;
using naim::controller::PlaneHttpService;

constexpr const char* kNode = "node-a";
constexpr const char* kForged = "forged-by-client";
constexpr const char* kSyncAccessHeader = "x-naim-knowledge-client-sync-access";
constexpr const char* kSyncModeHeader = "x-naim-knowledge-client-sync-mode";
constexpr const char* kTraceHeader = "x-naim-knowledge-retrieval-trace";

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

json ParsedOrText(const std::string& text) {
  auto value = json::parse(text, nullptr, false);
  return value.is_discarded() ? json(text) : value;
}

// The requests that reach a runtime, and the answer to each of them.
class FakeRuntime final {
 public:
  HttpResponse Answer(const std::string& method, const std::string& path, json headers,
                      const std::string& body) {
    {
      const std::lock_guard lock(mutex_);
      requests_.push_back(json{{"method", method},
                               {"path", path},
                               {"headers", std::move(headers)},
                               {"body", ParsedOrText(body)}});
    }
    HttpResponse response;
    response.headers["X-Runtime"] = "fake";
    if (path.find("runtime-missing") != std::string::npos) {
      response.status_code = 404;
      response.body = R"({"error":"unknown_item"})";
    } else if (path.find("runtime-text") != std::string::npos) {
      response.content_type = "text/plain";
      response.body = "plain text";
    } else {
      response.body = json{{"answered", path}, {"results", json::array()}}.dump();
    }
    return response;
  }

  json Take() {
    const std::lock_guard lock(mutex_);
    return std::exchange(requests_, json::array());
  }

 private:
  std::mutex mutex_;
  json requests_ = json::array();
};

// Runs the runtime-http-proxy assignments of a node as hostd does.
class FakeHostd final {
 public:
  FakeHostd(std::string db_path, FakeRuntime& runtime)
      : db_path_(std::move(db_path)), runtime_(runtime), worker_([this] { Run(); }) {}
  ~FakeHostd() {
    stopped_ = true;
    worker_.join();
  }

 private:
  void Run() {
    naim::ControllerStore store(db_path_);
    store.Initialize();
    while (!stopped_) {
      const auto assignment = store.ClaimNextHostAssignment(kNode);
      if (!assignment.has_value()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        continue;
      }
      const auto request = json::parse(assignment->desired_state_json);
      json headers = json::object();
      for (const auto& header : request.at("headers")) {
        headers[header.at(0).get<std::string>()] = header.at(1);
      }
      const auto path = request.at("path").get<std::string>();
      const auto answer =
          runtime_.Answer(request.at("method").get<std::string>(), path, std::move(headers),
                          request.at("body").get<std::string>());
      const bool fails = path.find("runtime-fail") != std::string::npos;
      store.UpdateHostAssignmentProgress(
          assignment->id, json{{"response",
                                {{"status_code", answer.status_code},
                                 {"content_type", answer.content_type},
                                 {"headers", answer.headers},
                                 {"body", answer.body}}}}
                              .dump());
      store.TransitionClaimedHostAssignment(
          assignment->id,
          fails ? naim::HostAssignmentStatus::Failed : naim::HostAssignmentStatus::Applied,
          fails ? "the node cannot reach the runtime" : "done");
    }
  }

  std::string db_path_;
  FakeRuntime& runtime_;
  std::atomic<bool> stopped_{false};
  std::thread worker_;
};

// An office on the controller node: an HTTP server on its published port.
class FakeLocalOffice final {
 public:
  FakeLocalOffice(int port, FakeRuntime& runtime) : runtime_(runtime) {
    naim::platform::EnsureSocketsInitialized();
    listener_ = socket(AF_INET, SOCK_STREAM, 0);
    Expect(naim::platform::IsSocketValid(listener_), "the fake office has no socket");
    int reuse = 1;
    setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse),
               sizeof(reuse));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(static_cast<std::uint16_t>(port));
    Expect(bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
               listen(listener_, 8) == 0,
           "the fake office cannot listen on port " + std::to_string(port));
    worker_ = std::thread([this] { Run(); });
  }
  ~FakeLocalOffice() {
#if !defined(_WIN32)
    shutdown(listener_, SHUT_RDWR);
#endif
    naim::platform::CloseSocket(listener_);
    worker_.join();
  }

 private:
  void Run() {
    for (;;) {
      const auto client = accept(listener_, nullptr, nullptr);
      if (!naim::platform::IsSocketValid(client)) {
        return;
      }
      std::string text;
      char buffer[8192];
      while (!Complete(text)) {
        const auto count = recv(client, buffer, sizeof(buffer), 0);
        if (count <= 0) {
          break;
        }
        text.append(buffer, static_cast<std::size_t>(count));
      }
      const auto request = ControllerHttpServerSupport::ParseHttpRequest(text);
      json headers = json::object();
      for (const auto& [key, value] : request.headers) {
        // The transport sets these headers.
        if (key != "host" && key != "content-length" && key != "connection") {
          headers[key] = value;
        }
      }
      const auto target = text.substr(text.find(' ') + 1);
      const auto answer = runtime_.Answer(request.method, target.substr(0, target.find(' ')),
                                          std::move(headers), request.body);
      const std::string response =
          "HTTP/1.1 " + std::to_string(answer.status_code) +
          " Status\r\nContent-Type: " + answer.content_type +
          "\r\nX-Runtime: fake\r\nContent-Length: " + std::to_string(answer.body.size()) +
          "\r\nConnection: close\r\n\r\n" + answer.body;
      send(client, response.data(), response.size(), 0);
      naim::platform::CloseSocket(client);
    }
  }

  static bool Complete(const std::string& text) {
    const auto end = text.find("\r\n\r\n");
    if (end == std::string::npos) {
      return false;
    }
    const auto length = text.find("Content-Length: ");
    return length == std::string::npos || length > end ||
           text.size() >= end + 4 + std::stoul(text.substr(length + 16));
  }

  FakeRuntime& runtime_;
  naim::platform::SocketHandle listener_ = naim::platform::kInvalidSocket;
  std::thread worker_;
};

struct Step {
  std::string name;
  // "" (no credential), "admin", "writer", "subject" or "office".
  std::string caller;
  std::string method;
  std::string path;
  std::string body;
};

class RuntimeProxyRecorder final {
 public:
  explicit RuntimeProxyRecorder(const fs::path& root)
      : db_path_((root / "controller.sqlite").string()),
        artifacts_root_((root / "artifacts").string()),
        plane_(factory_.CreatePlaneHttpService()),
        interaction_(InteractionHttpSupport(runtime_support_, policy_, interaction_runtime_,
                                            naim::test::kDefaultSettings.control)),
        router_(db_path_, artifacts_root_, false, auth_, interaction_, health_, {},
                PostAuthHandlers(knowledge_, plane_), naim::test::kDefaultSettings, Deps()) {
    Seed();
    hostd_ = std::make_unique<FakeHostd>(db_path_, runtime_);
    local_office_ = std::make_unique<FakeLocalOffice>(OfficePort("local"), runtime_);
  }

  json Run(const std::vector<Step>& steps) {
    json records = json::array();
    for (const auto& step : steps) {
      const auto request = BuildRequest(step);
      HttpResponse response;
      {
        const naim::controller::ControllerRequestContext::Scope scope(request);
        response = router_.HandleRequest(request);
      }
      records.push_back(Normalized(json{{"step", step.name},
                                        {"upstream", runtime_.Take()},
                                        {"response",
                                         {{"status", response.status_code},
                                          {"content_type", response.content_type},
                                          {"headers", response.headers},
                                          {"body", ParsedOrText(response.body)}}}}));
    }
    return records;
  }

  static std::string SubjectScope() {
    return "external_subject:id-subject:" + naim::ComputeSha256Hex("alpha:id-subject:user-1");
  }

 private:
  static naim::DesiredState Plane(const std::string& name, const std::string& node, bool office) {
    json value{
        {"version", 2},
        {"plane_name", name},
        {"plane_mode", "llm"},
        {"placement", {{"execution_node", node}}},
        {"model",
         {{"source", {{"type", "local"}, {"path", "/models/demo"}}},
          {"materialization", {{"mode", "reference"}, {"local_path", "/models/demo"}}},
          {"served_model_name", name + "-model"}}},
        {"runtime", {{"engine", "llama.cpp"}, {"workers", 1}}},
        {"infer", {{"replicas", 1}}},
        {"knowledge",
         {{"enabled", true},
          {"service_id", "kv_default"},
          {"selected_knowledge_ids", json::array({"knowledge.alpha"})}}},
        {"app", {{"enabled", false}}},
    };
    if (office) {
      value["office"] = {{"enabled", true}};
    }
    naim::DesiredStateV2Validator::ValidateOrThrow(value);
    return naim::DesiredStateV2Renderer::Render(value);
  }

  static naim::InstanceSpec Office(const naim::DesiredState& state) {
    for (const auto& instance : state.instances) {
      if (instance.role == naim::InstanceRole::Office) {
        return instance;
      }
    }
    throw std::runtime_error("the plane " + state.plane_name + " has no office");
  }

  int OfficePort(const std::string& plane) const {
    naim::ControllerStore store(db_path_);
    store.Initialize();
    return Office(*store.LoadDesiredState(plane)).published_ports.front().host_port;
  }

  void Seed() {
    naim::ControllerStore store(db_path_);
    store.Initialize();
    const auto admin = store.CreateBootstrapAdmin("admin");
    naim::AuthSessionRecord session;
    session.token_hash = naim::ComputeSha256Hex("runtime-proxy-admin");
    session.user_id = admin.id;
    session.session_kind = "web";
    session.expires_at = "2099-01-01 00:00:00";
    store.InsertAuthSession(session);
    const auto invite = naim::ComputeSha256Hex("invite");
    store.CreateRegistrationInvite(admin.id, invite, session.expires_at);
    session.token_hash = naim::ComputeSha256Hex("runtime-proxy-viewer");
    session.user_id = store.CreateInvitedUser(invite, "viewer").id;
    store.InsertAuthSession(session);
    AddKey(store, "writer",
           {"plane:access", "controller:read", "knowledge:read", "knowledge:write",
            "knowledge:delete"});
    AddKey(store, "subject",
           {"plane:access", "subject:access", "knowledge:read", "knowledge:write",
            "knowledge:delete"});
    AddNode(store, kNode, 600);
    AddNode(store, "node-stale", -600);
    AddKnowledge("kv_default", kNode);
    AddKnowledge("kv_stale", "node-stale");
    store.ReplaceDesiredState(Plane("alpha", kNode, true), 1);
    store.ReplaceDesiredState(Plane("local", "local-hostd", true), 1);
    store.ReplaceDesiredState(Plane("silent", "local-hostd", true), 1);
    store.ReplaceDesiredState(Plane("new", "local-hostd", true), 1);
    store.ReplaceDesiredState(Plane("bare", kNode, false), 1);
    for (const auto* plane : {"alpha", "local", "silent"}) {
      tokens_[plane] = store.LoadOrCreatePlaneRuntimeToken(plane);
    }
  }

  static void AddKey(naim::ControllerStore& store, const std::string& name, const json& scopes) {
    naim::ServiceAccountRecord account;
    account.id = "id-" + name;
    account.name = name;
    account.token_hash = naim::ComputeSha256Hex("naim_key_" + name);
    account.scopes_json = scopes.dump();
    account.expires_at = "2099-01-01 00:00:00";
    store.InsertServiceAccount(account);
  }

  static void AddNode(naim::ControllerStore& store, const std::string& name, int seconds) {
    naim::RegisteredHostRecord host;
    host.node_name = name;
    host.registration_state = "registered";
    host.onboarding_state = "completed";
    host.session_state = "connected";
    host.transport_mode = "out";
    host.execution_mode = "mixed";
    host.derived_role = "storage";
    host.storage_role_enabled = true;
    host.session_expires_at = ControllerTimeSupport::SqlTimestampAfterSeconds(seconds);
    host.last_heartbeat_at = seconds > 0
                                 ? ControllerTimeSupport::UtcNowSqlTimestamp()
                                 : ControllerTimeSupport::SqlTimestampAfterSeconds(seconds);
    host.capabilities_json = R"({"storage_root":"/srv/naim-storage"})";
    store.UpsertRegisteredHost(host);
  }

  void AddKnowledge(const std::string& service_id, const std::string& node) const {
    naim::controller::KnowledgeVaultServiceRecord record;
    record.service_id = service_id;
    record.node_name = node;
    record.image = "registry.example.org/naim/knowledge-runtime:latest";
    record.status = "ready";
    record.schema_version = "knowledge.v1";
    record.index_epoch = "idx_0";
    record.updated_at = ControllerTimeSupport::UtcNowSqlTimestamp();
    naim::controller::KnowledgeVaultServiceRepository{}.UpsertService(db_path_, record);
  }

  HttpRequest BuildRequest(const Step& step) const {
    auto request = ControllerHttpServerSupport::ParseHttpRequest(step.method + " " + step.path +
                                                                 " HTTP/1.1\r\n\r\n");
    request.body = step.body;
    request.remote_address = "127.0.0.1";
    request.headers = {
        // The HTTP server gives the header names in lower case.
        {"content-type", "application/json"},
        {"host", "naim.test"},
        {std::string(naim::knowledge::kProtectedScopesHeader),
         json::array({std::string("owner:") + kForged}).dump()},
        {kSyncAccessHeader, json{{"owner_scope", kForged}}.dump()},
        {kSyncModeHeader, kForged},
        {kTraceHeader, json{{"trace_id", kForged}}.dump()},
        {"x-naim-knowledge-service-token", kForged},
        {"x-naim-custom", kForged},
    };
    if (step.caller == "admin" || step.caller == "viewer") {
      request.headers["cookie"] = "naim.sid=runtime-proxy-" + step.caller;
    } else if (step.caller == "office") {
      naim::ControllerStore store(db_path_);
      store.Initialize();
      const auto office = Office(*store.LoadDesiredState("alpha"));
      request.headers["authorization"] = "Bearer " + tokens_.at("alpha");
      request.headers["x-naim-plane-runtime-role"] = "office";
      request.headers["x-naim-plane-runtime-plane"] = "alpha";
      request.headers["x-naim-plane-runtime-instance"] = office.name;
      request.headers["x-naim-plane-runtime-node"] = office.node_name;
    } else if (!step.caller.empty()) {
      request.headers["authorization"] = "Bearer naim_key_" + step.caller;
      if (step.caller == "subject") {
        request.headers["x-naim-subject-id"] = "user-1";
      }
    }
    return request;
  }

  static std::vector<std::unique_ptr<naim::controller::IControllerHttpRouteHandler>>
  PostAuthHandlers(naim::controller::KnowledgeVaultHttpService& knowledge,
                   PlaneHttpService& plane) {
    std::vector<std::unique_ptr<naim::controller::IControllerHttpRouteHandler>> handlers;
    handlers.push_back(
        std::make_unique<naim::controller::KnowledgeVaultHttpRouteHandler>(knowledge));
    handlers.push_back(std::make_unique<naim::controller::PlaneHttpRouteHandler>(plane));
    return handlers;
  }

  static naim::controller::ControllerHttpRouter::Deps Deps() {
    naim::controller::ControllerHttpRouter::Deps deps;
    deps.build_json_response = [](int status, const json& payload,
                                  const std::map<std::string, std::string>& headers) {
      return naim::controller::HttpMessageSupport::BuildJsonResponse(status, payload, headers);
    };
    return deps;
  }

  // Replaces the values that are different in each run.
  json Normalized(const json& value) const {
    static const std::set<std::string> kTimes{"session_expires_at", "last_heartbeat_at",
                                              "heartbeat_age_seconds"};
    if (value.is_object()) {
      json result = json::object();
      for (const auto& [key, item] : value.items()) {
        result[key] = kTimes.contains(key) ? json("<time>") : Normalized(item);
      }
      return result;
    }
    if (value.is_array()) {
      json result = json::array();
      for (const auto& item : value) {
        result.push_back(Normalized(item));
      }
      return result;
    }
    if (!value.is_string()) {
      return value;
    }
    auto text = value.get<std::string>();
    for (const auto& [plane, token] : tokens_) {
      for (auto at = text.find(token); at != std::string::npos; at = text.find(token)) {
        text.replace(at, token.size(), "<token of " + plane + ">");
      }
    }
    return text;
  }

  std::string db_path_;
  std::string artifacts_root_;
  std::map<std::string, std::string> tokens_;
  FakeRuntime runtime_;
  AuthSupportService auth_;
  naim::controller::KnowledgeVaultHttpService knowledge_{naim::test::kDefaultSettings.control};
  naim::controller::ControllerComponentFactory factory_{naim::test::kDefaultSettings};
  PlaneHttpService plane_;
  naim::controller::ControllerRuntimeSupportService runtime_support_;
  naim::controller::DesiredStatePolicyService policy_;
  naim::controller::InteractionRuntimeSupportService interaction_runtime_;
  InteractionHttpService interaction_;
  naim::controller::ControllerHealthService health_;
  naim::controller::ControllerHttpRouter router_;
  std::unique_ptr<FakeHostd> hostd_;
  std::unique_ptr<FakeLocalOffice> local_office_;
};

std::string SyncBody() {
  return json{{"protocol_version", 2},
              {"cursor", "c1"},
              {"expected_sync_identity",
               {{"plane_name", "alpha"},
                {"service_account_id", "id-subject"},
                {"subject_handle", RuntimeProxyRecorder::SubjectScope()}}}}
      .dump();
}

std::vector<Step> KnowledgeSteps() {
  const std::string vault = "/api/v1/knowledge-vault";
  const std::string plane = "/api/v1/planes/alpha/knowledge-vault";
  const std::string memory = "/api/v1/planes/alpha/subjects/memory";
  const std::string reflection = "/api/v1/planes/alpha/reflection";
  return {
      {"knowledge search", "admin", "POST", vault + "/search", R"({"query":"alpha"})"},
      {"knowledge search writer", "writer", "POST", vault + "/search", "{}"},
      {"knowledge search anonymous", "", "POST", vault + "/search", "{}"},
      {"knowledge search empty body", "admin", "POST", vault + "/search", ""},
      {"knowledge block read", "admin", "GET", vault + "/blocks/b1", ""},
      {"knowledge block write", "admin", "PUT", vault + "/blocks/b1", R"({"title":"t"})"},
      {"knowledge block delete", "admin", "DELETE", vault + "/blocks/b1", ""},
      {"knowledge jobs is not forwarded", "admin", "GET", vault + "/jobs?status=in%20progress", ""},
      {"knowledge catalog", "admin", "GET", vault + "/catalog?term=a%26b", ""},
      {"knowledge merges", "admin", "GET",
       vault + "/replica-merges/status?plane_id=alpha&service_id=kv_default", ""},
      {"knowledge graph query", "admin", "GET",
       vault + "/graph-neighborhood?plane_id=alpha&selected_knowledge_ids=a,b", ""},
      {"knowledge checkpoint query", "admin", "GET",
       vault + "/client-sync/status?checkpoint_sequence=7", ""},
      {"knowledge export operator", "admin", "POST", vault + "/client-sync/export",
       R"({"cursor":"c1"})"},
      {"knowledge push operator", "admin", "POST", vault + "/client-sync/push", "{}"},
      {"knowledge runtime error", "admin", "GET", vault + "/blocks/runtime-missing", ""},
      {"knowledge runtime text", "admin", "GET", vault + "/blocks/runtime-text", ""},
      {"knowledge node failure", "admin", "GET", vault + "/blocks/runtime-fail", ""},
      {"knowledge unknown service", "admin", "POST", vault + "/search?service_id=kv_missing",
       "{}"},
      {"knowledge stale node", "admin", "POST", vault + "/search?service_id=kv_stale", "{}"},
      {"knowledge unknown route", "admin", "GET", vault + "/nothing", ""},
      {"plane private block", "writer", "GET", plane + "/blocks/skill-data-1", ""},
      {"plane private scope", "writer", "POST", plane + "/search",
       R"({"query":"alpha","scope_ids":["owner:x"]})"},
      {"plane search owner scope", "writer", "POST", plane + "/search",
       R"({"query":"alpha","owner_scope":"owner:x"})"},
      {"plane search", "writer", "POST", plane + "/search", R"({"query":"alpha"})"},
      {"plane context", "writer", "POST", plane + "/context", R"({"query":"alpha"})"},
      {"plane service override", "admin", "POST", plane + "/search?service_id=kv_missing", "{}"},
      {"plane export operator", "admin", "POST", plane + "/client-sync/export",
       R"({"limit":5})"},
      {"plane export", "writer", "POST", plane + "/client-sync/export",
       R"({"limit":5,"plane_only":false,"plane_id":"beta","selected_knowledge_ids":["other"]})"},
      {"plane export empty body", "writer", "POST", plane + "/client-sync/export", ""},
      {"plane export viewer", "viewer", "POST", plane + "/client-sync/export",
       R"({"plane_only":false})"},
      {"plane push operator", "admin", "POST", plane + "/client-sync/push", R"({"writes":[]})"},
      {"plane push", "writer", "POST", plane + "/client-sync/push",
       R"({"writes":[],"plane_only":false,"plane_id":"beta","selected_knowledge_ids":["other"]})"},
      {"plane push viewer", "viewer", "POST", plane + "/client-sync/push",
       R"({"writes":[],"plane_only":false})"},
      {"plane record operator", "admin", "POST", plane + "/overlays", R"({"capsule_id":"c"})"},
      {"plane record overlay", "writer", "POST", plane + "/overlays",
       R"({"capsule_id":"c","plane_only":false,"plane_id":"beta","selected_knowledge_ids":["x"]})"},
      {"plane record import", "writer", "POST", plane + "/markdown-import", R"({"files":[]})"},
      {"plane record merge", "writer", "POST", plane + "/replica-merges/trigger",
       R"({"capsule_id":"c"})"},
      {"plane record review", "writer", "PUT", plane + "/reviews/r1", R"({"action":"accept"})"},
      {"plane record block delete", "writer", "DELETE", plane + "/blocks/b1", ""},
      {"plane record source delete", "writer", "DELETE", plane + "/sources/s1", ""},
      {"plane record purge prefix", "writer", "POST", plane + "/blocks/purge-prefix",
       R"({"block_id_prefix":"b"})"},
      {"plane record relation", "writer", "POST", plane + "/relations",
       R"({"relation_id":"r1","from_block_id":"b1","to_block_id":"b2"})"},
      {"plane record relation delete", "writer", "DELETE", plane + "/relations/r1", ""},
      {"private closed operator", "admin", "POST", plane + "/blocks", R"({"block_id":"b1"})"},
      {"private closed block", "writer", "POST", plane + "/blocks",
       R"({"block_id":"b1","private_closed":false})"},
      {"private closed purge", "writer", "POST", plane + "/blocks/purge-batch",
       R"({"block_ids":["b1"]})"},
      {"private closed head", "writer", "PUT", plane + "/heads/k1", R"({"head_block_id":"b1"})"},
      {"subject export", "subject", "POST", plane + "/client-sync/export", SyncBody()},
      {"subject push", "subject", "POST", plane + "/client-sync/push", SyncBody()},
      {"subject export identity changed", "subject", "POST", plane + "/client-sync/export",
       R"({"protocol_version":2,"expected_sync_identity":{}})"},
      {"subject search refused", "subject", "POST", plane + "/search", "{}"},
      {"subject memory write", "subject", "POST", memory, R"({"key":"color","value":"blue"})"},
      {"subject memory read", "subject", "GET", memory + "?key=color", ""},
      {"subject memory list", "subject", "GET", memory + "?limit=5", ""},
      {"subject memory search", "subject", "POST", memory + "/search", R"({"query":"color"})"},
      {"subject memory delete", "subject", "DELETE", memory, R"({"key":"color"})"},
      {"reflection scan", "office", "POST", reflection,
       R"({"tool":"naim_knowledge_scan","arguments":{"limit":3}})"},
      {"reflection unknown tool", "office", "POST", reflection, R"({"tool":"nothing"})"},
      {"reflection wrong method", "office", "GET", reflection, ""},
  };
}

std::vector<Step> OfficeSteps() {
  const std::string remote = "/api/v1/planes/alpha/office";
  const std::string local = "/api/v1/planes/local/office";
  return {
      {"office state", "admin", "GET", remote, ""},
      {"office events", "admin", "GET", remote + "/events?after=3&limit=2&wait_ms=5", ""},
      {"office task", "writer", "POST", remote + "/tasks", R"({"title":"t"})"},
      {"office approval user", "admin", "POST", remote + "/approvals/a1",
       R"({"decision":"approve","decided_by":"forged-by-client"})"},
      {"office approval service", "writer", "POST", remote + "/approvals/a1/",
       R"({"decision":"approve"})"},
      {"office approval text body", "admin", "POST", remote + "/approvals/a1", "not json"},
      {"office runtime error", "admin", "GET", remote + "/runtime-missing", ""},
      {"office runtime text", "admin", "GET", remote + "/runtime-text", ""},
      {"office node failure", "admin", "GET", remote + "/runtime-fail", ""},
      {"office wrong method", "admin", "PUT", remote + "/tasks", "{}"},
      {"office unsafe path", "admin", "GET", remote + "/../health", ""},
      {"office unknown query", "admin", "GET", remote + "/events?other=1", ""},
      {"office anonymous", "", "GET", remote, ""},
      {"office unknown plane", "admin", "GET", "/api/v1/planes/missing/office", ""},
      {"office disabled", "admin", "GET", "/api/v1/planes/bare/office", ""},
      {"office without token", "admin", "GET", "/api/v1/planes/new/office", ""},
      {"office unreachable", "admin", "GET", "/api/v1/planes/silent/office", ""},
      {"local office state", "admin", "GET", local + "/", ""},
      {"local office events", "admin", "GET", local + "/events?after=3&wait_ms=5", ""},
      {"local office approval", "admin", "POST", local + "/approvals/a1",
       R"({"decision":"reject"})"},
      {"local office runtime error", "admin", "GET", local + "/runtime-missing", ""},
  };
}

// The header rules do not use the golden file, so an update of the golden
// file cannot hide a forged header.
void CheckHeaders(const json& records) {
  const std::string scopes_header(naim::knowledge::kProtectedScopesHeader);
  const std::set<std::string> subject_memory{"subject memory write", "subject memory read",
                                             "subject memory list", "subject memory search",
                                             "subject memory delete"};
  const std::set<std::string> subject_sync{"subject export", "subject push"};
  const std::set<std::string> operator_sync{"knowledge export operator",
                                            "knowledge push operator",
                                            "plane export operator", "plane export",
                                            "plane export empty body", "plane export viewer",
                                            "plane push operator", "plane push",
                                            "plane push viewer"};
  int memory_requests = 0;
  int sync_requests = 0;
  int plane_limits = 0;
  int private_limits = 0;
  for (const auto& record : records) {
    const auto step = record.at("step").get<std::string>();
    for (const auto& request : record.at("upstream")) {
      const auto& headers = request.at("headers");
      Expect(headers.dump().find(kForged) == std::string::npos,
             step + ": a client header reached the runtime: " + headers.dump());
      Expect(!headers.contains(kTraceHeader), step + ": the retrieval trace is not from a model");
      Expect(headers.contains(scopes_header) == subject_memory.contains(step),
             step + ": only an owner request names protected scopes");
      Expect(headers.contains(kSyncAccessHeader) == subject_sync.contains(step),
             step + ": only a checked subject gets a sync context");
      const std::string mode = subject_sync.contains(step)    ? "subject"
                               : operator_sync.contains(step) ? "operator"
                                                              : "";
      Expect(headers.value(kSyncModeHeader, std::string()) == mode,
             step + ": the controller selects the sync mode");
      if (subject_memory.contains(step)) {
        ++memory_requests;
        Expect(json::parse(headers.at(scopes_header).get<std::string>()) ==
                   json::array({RuntimeProxyRecorder::SubjectScope()}),
               step + ": the protected scope is the checked subject");
      }
      if (subject_sync.contains(step)) {
        ++sync_requests;
        const auto access = json::parse(headers.at(kSyncAccessHeader).get<std::string>());
        Expect(access.at("owner_scope") == RuntimeProxyRecorder::SubjectScope() &&
                   access.at("plane_id") == "alpha",
               step + ": the sync context is the checked subject");
      }
      if (step.starts_with("plane export") || step.starts_with("plane push") ||
          step.starts_with("plane record")) {
        ++plane_limits;
        Expect(request.at("body").value("plane_only", false) == !step.ends_with("operator"),
               step + ": only a request of an administrator has all planes");
        Expect(request.at("body").at("plane_id") == "alpha" &&
                   request.at("body").at("selected_knowledge_ids") ==
                       json::array({"knowledge.alpha"}),
               step + ": the controller selects the plane");
      }
      if (step.starts_with("private closed")) {
        ++private_limits;
        Expect(request.at("body").value("private_closed", false) == !step.ends_with("operator"),
               step + ": only a request of an administrator has the private records");
      }
      if (step.starts_with("local office")) {
        Expect(headers.at("authorization") == "Bearer <token of local>",
               step + ": the office gets only the plane runtime token");
      }
    }
  }
  Expect(memory_requests == 5 && sync_requests == 2 && plane_limits == 17 &&
             private_limits == 4,
         "each owner step and each subject sync step must reach the runtime");
}

// The knowledge proxy drops a query parameter that the runtime does not read.
// The golden file does not contain this step.
void CheckQueryFilter(const json& records) {
  Expect(records.at(0).at("upstream").at(0).at("path") == "/v1/catalog?term=a",
         "only the query parameters of the runtime go to the runtime: " + records.dump());
}

void CheckGolden(const json& actual) {
  const fs::path golden = NAIM_RUNTIME_PROXY_GOLDEN_FILE;
  const char* update = std::getenv("NAIM_RUNTIME_PROXY_GOLDEN_UPDATE");
  if (update != nullptr && std::string(update) == "1") {
    std::ofstream(golden) << actual.dump(2) << '\n';
    std::cout << "runtime proxy: golden file written (" << actual.size() << " steps)\n";
    return;
  }
  std::ifstream input(golden);
  Expect(input.good(), "runtime proxy: golden file is missing: " + golden.string());
  const auto expected = json::parse(input);
  Expect(expected.size() == actual.size(), "runtime proxy: the step count changed");
  int differences = 0;
  for (std::size_t index = 0; index < actual.size(); ++index) {
    if (expected.at(index) != actual.at(index)) {
      ++differences;
      std::cerr << "runtime proxy: step differs\n  expected: " << expected.at(index).dump()
                << "\n  actual:   " << actual.at(index).dump() << '\n';
    }
  }
  Expect(differences == 0,
         "runtime proxy: " + std::to_string(differences) + " steps differ from the golden file");
  std::cout << "runtime proxy: " << actual.size() << " steps match the golden file\n";
}

}  // namespace

int runtime_proxy_characterization_tests() {
  const fs::path root =
      fs::temp_directory_path() /
      ("naim-runtime-proxy-" +
       naim::ComputeSha256Hex(naim::RandomTokenBase64(12)).substr(0, 12));
  fs::create_directories(root);
  json records;
  {
    RuntimeProxyRecorder recorder(root);
    records = recorder.Run(KnowledgeSteps());
    const auto office = recorder.Run(OfficeSteps());
    records.insert(records.end(), office.begin(), office.end());
    CheckQueryFilter(recorder.Run({{"knowledge unknown query", "admin", "GET",
                                    "/api/v1/knowledge-vault/catalog?term=a&owner_scope=owner:x",
                                    ""}}));
  }
  std::error_code ignored;
  fs::remove_all(root, ignored);
  CheckHeaders(records);
  std::cout << "runtime proxy: no client header reaches a runtime\n";
  CheckGolden(records);
  return 0;
}
