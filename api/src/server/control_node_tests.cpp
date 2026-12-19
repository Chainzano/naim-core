#include "naim/api/server/control_node.h"

#include <chrono>
#include <filesystem>
#include <future>
#include <iostream>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#include "local_server_test_support.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/state/sqlite_store.h"

namespace {

using namespace std::chrono_literals;
using naim::ParseControllerEndpointTarget;
using naim::SendControllerHttpRequest;
using naim::controller::AuthSupportService;
using naim::controller::ControlNode;
using naim::controller::ControlNodeOptions;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("control_node_tests: " + message);
  }
}

bool Answers(int port) {
  try {
    const auto target = ParseControllerEndpointTarget("http://127.0.0.1:" + std::to_string(port));
    return SendControllerHttpRequest(target, "GET", "/health", {}, {}, 1000).status_code == 200;
  } catch (const std::exception&) {
    return false;
  }
}

// Another thread ends the server, and the same process can start it again.
void TestStop(const std::filesystem::path& folder, bool skills_factory) {
  const int port = naim::test::LocalSocket::FreePort();
  const ControlNode node({.db_path = (folder / "controller.sqlite").string(),
                          .artifacts_root = (folder / "artifacts").string(),
                          .listen_port = port});
  std::stop_source stop;
  auto served = std::async(std::launch::async, [&] {
    return skills_factory ? node.ServeSkillsFactory(stop.get_token())
                          : node.Serve(stop.get_token());
  });
  bool answered = false;
  for (int step = 0; step < 100 && !answered; ++step) {
    if (served.wait_for(100ms) == std::future_status::ready) {
      break;
    }
    answered = Answers(port);
  }
  // A client without a request does not delay the stop.
  const naim::test::LocalSocket idle;
  Expect(!answered || idle.Connect(port), "no connection");
  stop.request_stop();
  Expect(served.wait_for(ControlNode::kStopLimit) == std::future_status::ready,
         "the server does not stop in its time");
  Expect(served.get() == 0 && answered, "the server did not work");
  Expect(!Answers(port), "the server answers after the stop");
}

// A control node with the public name "<name>.example", and its administrator.
class NamedNode final {
 public:
  NamedNode(const std::filesystem::path& folder, const std::string& name)
      : node_(Options(folder / name, name)) {
    naim::ControllerStore store((folder / name / "controller.sqlite").string());
    store.Initialize();
    AuthSupportService auth;
    session_ = auth.CreateControllerSession(store, store.CreateBootstrapAdmin("admin").id, "web");
    served_ = std::async(std::launch::async, [this] { return node_.Serve(stop_.get_token()); });
    for (int step = 0; step < 100 && !Answers(port_); ++step) {
      std::this_thread::sleep_for(100ms);
    }
  }

  nlohmann::json Call(const std::string& method, const std::string& path) const {
    const auto target = ParseControllerEndpointTarget("http://127.0.0.1:" + std::to_string(port_));
    return nlohmann::json::parse(
        SendControllerHttpRequest(
            target, method, path, method == "GET" ? "" : "{}",
            {{"X-Naim-Session-Token", session_}, {"Content-Type", "application/json"}}, 5000)
            .body);
  }
  // The status line of an MCP call without a key.
  std::string McpStatus(const std::string& host) const {
    const naim::test::LocalSocket client;
    Expect(client.Connect(port_), "no connection");
    client.Send("POST /mcp HTTP/1.1\r\nHost: " + host + "\r\nContent-Length: 2\r\n\r\n{}");
    const auto answer = client.ReadAll(5s);
    return answer.substr(0, answer.find("\r\n"));
  }

 private:
  ControlNodeOptions Options(const std::filesystem::path& folder, const std::string& name) {
    std::filesystem::create_directories(folder / "artifacts");
    ControlNodeOptions options{.db_path = (folder / "controller.sqlite").string(),
                               .artifacts_root = (folder / "artifacts").string(),
                               .listen_port = port_};
    const auto origin = "https://" + name + ".example";
    options.settings.sign_in = {.rp_id = name + ".example", .origin = origin};
    options.settings.mcp.allowed_hosts = "mcp." + name + ".example";
    options.settings.control.links = {.url = origin, .invite_path = "/join/{}"};
    options.settings.control.telemetry.retention.hot_history_capacity = 100 + name.size();
    return options;
  }

  const int port_ = naim::test::LocalSocket::FreePort();
  const ControlNode node_;
  std::string session_;
  std::stop_source stop_;
  std::future<int> served_;

 public:
  ~NamedNode() { stop_.request_stop(); }
  NamedNode(const NamedNode&) = delete;
  NamedNode& operator=(const NamedNode&) = delete;
};

// The settings of a node have no effect on another node of the same process.
void TestTwoNodes(const std::filesystem::path& folder) {
  const NamedNode first(folder, "first");
  const NamedNode second(folder, "second");
  const auto check = [](const NamedNode& node, const std::string& name, const std::string& other) {
    const auto state = node.Call("GET", "/api/v1/auth/state");
    Expect(state.at("rp_id") == name + ".example" &&
               state.at("origin") == "https://" + name + ".example",
           "wrong sign-in settings: " + state.dump());
    const auto invite = node.Call("POST", "/api/v1/auth/invites");
    Expect(invite.at("invite").at("registration_url").get<std::string>().starts_with(
               "https://" + name + ".example/join/"),
           "wrong public link of the node " + name);
    Expect(node.Call("GET", "/api/v1/telemetry/snapshot").at("history_capacity") ==
               100 + name.size(),
           "wrong telemetry settings of the node " + name);
    Expect(node.McpStatus("mcp." + name + ".example").contains(" 401 ") &&
               node.McpStatus("mcp." + other + ".example").contains(" 403 "),
           "wrong MCP hosts of the node " + name);
  };
  check(first, "first", "second");
  check(second, "second", "first");
  check(first, "first", "second");
}

}  // namespace

int control_node_tests() {
  const naim::test::TemporaryFolder folder;
  std::filesystem::create_directories(folder.Path() / "artifacts");
  TestStop(folder.Path(), false);
  TestStop(folder.Path(), false);
  TestStop(folder.Path(), true);
  TestTwoNodes(folder.Path());
  std::cout << "control node tests passed\n";
  return 0;
}
