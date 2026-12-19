#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#include "default_settings.h"
#include "naim/control/skills/plane_skill_runner_client.h"
#include "naim/core/platform_compat.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/desired_state_v2_validator.h"
#include "naim/state/sqlite_store.h"

namespace {

const auto& kNodes = naim::test::kDefaultSettings.control.node_names;

namespace fs = std::filesystem;
using nlohmann::json;
using naim::controller::PlaneSkillRunnerCall;
using naim::controller::PlaneSkillRunnerUnavailable;
using naim::controller::SkillRunnerUnavailable;
using naim::controller::RunPlaneSkill;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

// Answers one HTTP request with a fixed response and keeps the request text.
class OneRequestServer {
 public:
  OneRequestServer(int port, int status_code, std::string body) {
    naim::platform::EnsureSocketsInitialized();
    listener_ = socket(AF_INET, SOCK_STREAM, 0);
    Expect(naim::platform::IsSocketValid(listener_), "test runner socket failed");
    // The cases reuse the rendered runner port of the same plane.
    int reuse = 1;
    setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse),
               sizeof(reuse));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(static_cast<std::uint16_t>(port));
    const bool bound =
        bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0;
    Expect(bound, "test runner bind failed on port " + std::to_string(port) + ": " +
                      naim::platform::LastSocketErrorMessage());
#if defined(_WIN32)
    int length = sizeof(address);
#else
    socklen_t length = sizeof(address);
#endif
    Expect(getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) == 0,
           "test runner port missing");
    Expect(listen(listener_, 1) == 0, "test runner listen failed");
    port_ = ntohs(address.sin_port);
    thread_ = std::thread([this, status_code, body = std::move(body)]() {
      const auto client = accept(listener_, nullptr, nullptr);
      if (!naim::platform::IsSocketValid(client)) return;
      char buffer[65536];
      // The request is small: headers and a JSON body in a few reads.
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
      while (std::chrono::steady_clock::now() < deadline) {
        const auto count = recv(client, buffer, sizeof(buffer), 0);
        if (count <= 0) break;
        request_.append(buffer, static_cast<std::size_t>(count));
        const auto header_end = request_.find("\r\n\r\n");
        const auto length_at = request_.find("Content-Length: ");
        if (header_end != std::string::npos && length_at != std::string::npos &&
            request_.size() >= header_end + 4 +
                std::stoul(request_.substr(length_at + 16))) {
          break;
        }
      }
      const std::string response =
          "HTTP/1.1 " + std::to_string(status_code) +
          " Status\r\nContent-Type: application/json\r\nContent-Length: " +
          std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
      send(client, response.data(), response.size(), 0);
      naim::platform::CloseSocket(client);
    });
  }

  ~OneRequestServer() {
#if !defined(_WIN32)
    shutdown(listener_, SHUT_RDWR);
#endif
    naim::platform::CloseSocket(listener_);
    if (thread_.joinable()) thread_.join();
  }

  int port() const { return port_; }
  const std::string& request() {
    if (thread_.joinable()) thread_.join();
    return request_;
  }

 private:
  naim::platform::SocketHandle listener_ = naim::platform::kInvalidSocket;
  int port_ = 0;
  std::string request_;
  std::thread thread_;
};

std::string MakeTempDbPath() {
  const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto root =
      fs::temp_directory_path() / ("naim-plane-skill-runner-tests-" + std::to_string(suffix));
  fs::create_directories(root);
  return (root / "controller.sqlite").string();
}

// Stores a plane with a skill runner on `node_name` and returns the published
// host port of the runner. The store renders the port from the plane name.
int StoreRunnerPlane(const std::string& db_path, const std::string& node_name) {
  const json value{
      {"version", 2},
      {"plane_name", "alpha"},
      {"plane_mode", "llm"},
      {"placement", {{"execution_node", node_name}}},
      {"model",
       {{"source", {{"type", "local"}, {"path", "/models/qwen"}}},
        {"materialization", {{"mode", "reference"}, {"local_path", "/models/qwen"}}},
        {"served_model_name", "alpha-model"}}},
      {"runtime", {{"engine", "llama.cpp"}, {"workers", 1}}},
      {"infer", {{"replicas", 1}}},
      {"skills", {{"enabled", true}, {"programs", {{"enabled", true}}}}},
      {"app", {{"enabled", false}}},
  };
  naim::DesiredStateV2Validator::ValidateOrThrow(value);
  const auto state = naim::DesiredStateV2Renderer::Render(value);
  naim::ControllerStore store(db_path);
  store.Initialize();
  store.ReplaceDesiredState(state, 1);
  const auto stored = store.LoadDesiredState("alpha");
  for (const auto& instance : stored->instances) {
    if (instance.role == naim::InstanceRole::SkillRunner) {
      Expect(instance.node_name == node_name, "the runner must run on the plane node");
      return instance.published_ports.front().host_port;
    }
  }
  throw std::runtime_error("the stored plane has no skill runner");
}

bool Unavailable(const std::string& db_path, const json& request, int timeout_ms) {
  try {
    RunPlaneSkill(kNodes, db_path, "alpha", request, timeout_ms);
  } catch (const PlaneSkillRunnerUnavailable&) {
    return true;
  }
  return false;
}

}  // namespace

int plane_skill_runner_client_tests() {
  const json request = {{"chain", json::array()}, {"arguments", json::object()}};
  {
    const auto db_path = MakeTempDbPath();
    naim::ControllerStore store(db_path);
    store.Initialize();
    Expect(Unavailable(db_path, request, 1000), "a plane without a runner must be unavailable");
    std::cout << "ok: skill-runner-missing" << '\n';
  }
  {
    const auto db_path = MakeTempDbPath();
    StoreRunnerPlane(db_path, "local-hostd");
    Expect(Unavailable(db_path, request, 1000),
           "a runner without a plane runtime token must be unavailable");
    std::cout << "ok: skill-runner-needs-token" << '\n';
  }
  {
    const auto db_path = MakeTempDbPath();
    OneRequestServer server(StoreRunnerPlane(db_path, "local-hostd"), 200, R"({"status":"completed","progress":[]})");
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto token = store.LoadOrCreatePlaneRuntimeToken("alpha");
    const auto response = RunPlaneSkill(kNodes, db_path, "alpha", request, 5000);
    Expect(response.status_code == 200 && response.body.value("status", "") == "completed",
           "the runner answer must reach the caller");
    const auto& sent = server.request();
    Expect(sent.starts_with("POST /v1/run HTTP/1.1\r\n"), "the client must call /v1/run");
    Expect(sent.find("Authorization: Bearer " + token + "\r\n") != std::string::npos,
           "the client must send the plane runtime token");
    Expect(sent.find(request.dump()) != std::string::npos, "the client must send the request");
    std::cout << "ok: skill-runner-local-run" << '\n';
  }
  {
    const auto db_path = MakeTempDbPath();
    OneRequestServer server(StoreRunnerPlane(db_path, "local-hostd"), 503, R"({"error":"busy"})");
    naim::ControllerStore(db_path).LoadOrCreatePlaneRuntimeToken("alpha");
    const auto response = RunPlaneSkill(kNodes, db_path, "alpha", request, 5000);
    Expect(response.status_code == 503 && response.body.value("error", "") == "busy",
           "a busy runner answer must reach the caller");
    std::cout << "ok: skill-runner-busy" << '\n';
  }
  {
    const auto db_path = MakeTempDbPath();
    OneRequestServer server(StoreRunnerPlane(db_path, "local-hostd"), 503, R"({"error":"cgroup_unavailable"})");
    naim::ControllerStore(db_path).LoadOrCreatePlaneRuntimeToken("alpha");
    Expect(Unavailable(db_path, request, 5000),
           "a runner without call cgroups must be unavailable");
    std::cout << "ok: skill-runner-cgroup-unavailable" << '\n';
  }
  {
    const auto db_path = MakeTempDbPath();
    const int port = StoreRunnerPlane(db_path, "remote-node");
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto token = store.LoadOrCreatePlaneRuntimeToken("alpha");
    // No hostd answers in the test, so the proxy route times out.
    auto timed_out = std::async(std::launch::async,
                                [&] { return Unavailable(db_path, request, 1000); });
    auto assignments = store.LoadHostAssignments("remote-node");
    while (assignments.empty() &&
           timed_out.wait_for(std::chrono::milliseconds(5)) != std::future_status::ready) {
      assignments = store.LoadHostAssignments("remote-node");
    }
    Expect(timed_out.get(), "a proxy timeout must be unavailable");
    Expect(assignments.size() == 1, "the runner call must queue one hostd proxy assignment");
    const auto payload = json::parse(assignments.front().desired_state_json);
    Expect(payload.value("policy", "") == "skill-runner" &&
               payload.value("path", "") == "/v1/run" &&
               payload.value("target_port", 0) == port,
           "the hostd proxy assignment must use the skill-runner policy");
    Expect(payload.value("plane_name", "") == "alpha",
           "the hostd proxy assignment must name the plane of the runner");
    Expect(assignments.front().desired_state_json.find(token) == std::string::npos,
           "the plane runtime token must not be in the hostd proxy assignment");
    const auto abandoned = store.LoadHostAssignments("remote-node").front();
    Expect(abandoned.status == naim::HostAssignmentStatus::Superseded &&
               abandoned.desired_state_json.find("/v1/run") == std::string::npos,
           "a timed out request must end without its payload");
    std::cout << "ok: skill-runner-hostd-proxy" << '\n';
  }
  {
    const auto db_path = MakeTempDbPath();
    OneRequestServer server(StoreRunnerPlane(db_path, "local-hostd"), 200,
                            R"({"passed":true,"problems":[]})");
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto token = store.LoadOrCreatePlaneRuntimeToken("alpha");
    const json check = {{"chain", json::array()}, {"inputSchema", json::object()}};
    const auto body = PlaneSkillRunnerCall(kNodes, db_path, "alpha")("check", check);
    Expect(body.value("passed", false), "the review answer must reach SkillsFactory");
    const auto& sent = server.request();
    Expect(sent.starts_with("POST /v1/check HTTP/1.1\r\n"),
           "the review runner must call /v1/check of the plane runner");
    Expect(sent.find("Authorization: Bearer " + token + "\r\n") != std::string::npos,
           "the review runner must send the plane runtime token");
    std::cout << "ok: skill-runner-plane-review" << '\n';
  }
  {
    const auto db_path = MakeTempDbPath();
    OneRequestServer server(StoreRunnerPlane(db_path, "local-hostd"), 503, R"({"error":"busy"})");
    naim::ControllerStore(db_path).LoadOrCreatePlaneRuntimeToken("alpha");
    bool unavailable = false;
    try {
      PlaneSkillRunnerCall(kNodes, db_path, "alpha")("test", json{{"chain", json::array()}});
    } catch (const SkillRunnerUnavailable& error) {
      unavailable = std::string(error.what()).find("HTTP 503") != std::string::npos;
    }
    Expect(unavailable, "a busy plane runner must keep the draft (runner unavailable)");
    const auto missing = MakeTempDbPath();
    naim::ControllerStore(missing).Initialize();
    unavailable = false;
    try {
      PlaneSkillRunnerCall(kNodes, missing, "alpha")("check", json{{"chain", json::array()}});
    } catch (const SkillRunnerUnavailable&) {
      unavailable = true;
    }
    Expect(unavailable, "a plane without a runner must keep the draft (runner unavailable)");
    std::cout << "ok: skill-runner-plane-review-unavailable" << '\n';
  }
  return 0;
}
