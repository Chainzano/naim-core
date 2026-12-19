#include <httplib.h>

#include <chrono>
#include <iostream>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

#include "default_settings.h"
#include "naim/control/plane/plane_app_service.h"
#include "naim/state/sqlite_store.h"
#include "test_folder.h"

using naim::controller::PlaneAppService;
using naim::controller::RuntimeResult;
using nlohmann::json;

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

naim::DesiredState PlaneWithApp(const std::string& node_name, int port) {
  naim::InstanceSpec app;
  app.name = "app-crm";
  app.role = naim::InstanceRole::App;
  app.node_name = node_name;
  app.environment["NAIM_APP_NAME"] = "crm";
  if (port > 0) {
    app.published_ports.push_back({"127.0.0.1", port, 8080});
  }
  naim::DesiredState state;
  state.plane_name = "maglev";
  state.instances.push_back(app);
  return state;
}

std::optional<RuntimeResult> Send(const std::string& db_path, const naim::DesiredState& state,
                                  const std::string& app, const std::string& path) {
  return PlaneAppService(naim::test::kDefaultSettings.control.node_names)
      .Send(db_path, state, app, "POST", path, "body",
                                {{"Content-Type", "text/plain"}});
}

void TestNoTarget(const std::string& db_path) {
  Expect(!Send(db_path, PlaneWithApp("", 18080), "mail", "/"),
         "an unknown application has a target");
  Expect(!Send(db_path, PlaneWithApp("", 0), "crm", "/"),
         "an application without a port has a target");
}

void TestDirectAnswer(const std::string& db_path) {
  httplib::Server app;
  app.Post(".*", [](const httplib::Request& request, httplib::Response& response) {
    response.status = 202;
    response.set_content(request.path + " " + request.body, "text/plain");
  });
  const int port = app.bind_to_any_port("127.0.0.1");
  std::jthread thread([&] { app.listen_after_bind(); });
  app.wait_until_ready();
  const auto state = PlaneWithApp("", port);
  const auto text = [&](const std::string& path) {
    const auto result = Send(db_path, state, "crm", path);
    Expect(
        result.has_value() && result->local() == nullptr && result->AsAnswer().status_code == 202,
        "the application did not answer");
    return result->AsAnswer().body;
  };
  const auto health = text("");
  const auto item = text("items/1");
  app.stop();
  Expect(health == "/health body" && item == "/items/1 body",
         "wrong requests: " + health + ", " + item);
}

// An application on another node gets its request through the queue of the node.
void TestNodeRoute(const std::string& db_path) {
  naim::HostAssignment assignment;
  std::jthread node([&] {
    naim::ControllerStore store(db_path);
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < end) {
      if (const auto claimed = store.ClaimNextHostAssignment("worker-a")) {
        assignment = *claimed;
        store.UpdateHostAssignmentProgress(
            claimed->id,
            json{{"response", {{"status_code", 200}, {"body", "from the node"}}}}.dump());
        store.TransitionClaimedHostAssignment(claimed->id, naim::HostAssignmentStatus::Applied, "");
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  });
  const auto result = Send(db_path, PlaneWithApp("worker-a", 18080), "crm", "/items");
  node.join();
  Expect(result.has_value() && result->AsAnswer().body == "from the node",
         "the answer of the node did not arrive");
  const auto request = json::parse(assignment.desired_state_json);
  Expect(assignment.plane_name.starts_with("runtime-http-proxy:app:maglev:crm:app-crm-maglev") &&
             request.at("target_port") == 18080 && request.at("path") == "/items" &&
             request.at("policy") == "app" && request.at("body_base64") == "Ym9keQ==",
         "wrong request for the node: " + assignment.desired_state_json);
}

}  // namespace

int plane_app_service_tests() {
  const TestFolder folder("plane-app-service");
  const auto db_path = folder.DatabasePath();
  naim::ControllerStore(db_path).Initialize();
  TestNoTarget(db_path);
  TestDirectAnswer(db_path);
  TestNodeRoute(db_path);
  std::cout << "plane app service tests passed\n";
  return 0;
}
