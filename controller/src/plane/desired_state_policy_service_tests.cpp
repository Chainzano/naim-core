#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "app/controller_time_support.h"
#include "plane/desired_state_policy_service.h"

#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/sqlite_store.h"

namespace {

namespace fs = std::filesystem;
using nlohmann::json;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void RegisterHost(naim::ControllerStore& store, const std::string& name, const std::string& role) {
  naim::RegisteredHostRecord host;
  host.node_name = name;
  host.registration_state = "registered";
  host.onboarding_state = "completed";
  host.session_state = "connected";
  host.transport_mode = "out";
  host.execution_mode = "mixed";
  host.derived_role = role;
  host.session_expires_at =
      naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(600);
  host.last_heartbeat_at = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  store.UpsertRegisteredHost(host);
}

json PlaneWithServices(const json& placement) {
  return json{
      {"version", 2},
      {"plane_name", "admission-plane"},
      {"plane_mode", "llm"},
      {"placement", placement},
      {"model",
       {{"source", {{"type", "local"}, {"path", "/models/qwen"}}},
        {"materialization", {{"mode", "reference"}, {"local_path", "/models/qwen"}}},
        {"served_model_name", "qwen-admission"}}},
      {"runtime", {{"engine", "llama.cpp"}, {"workers", 1}}},
      {"infer", {{"replicas", 1}}},
      {"worker", {{"gpu_device", "0"}}},
      {"app", {{"enabled", true}, {"image", "example/app:dev"}}},
  };
}

std::string AdmissionError(naim::ControllerStore& store, const json& plane) {
  const auto state = naim::DesiredStateV2Renderer::Render(plane);
  try {
    naim::controller::DesiredStatePolicyService{}.ValidateDesiredStateForControllerAdmission(
        store, state);
  } catch (const std::invalid_argument& error) {
    return error.what();
  }
  return {};
}

}  // namespace

int desired_state_policy_service_tests() {
  const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path db_path =
      fs::temp_directory_path() /
      ("naim-policy-service-tests-" + std::to_string(suffix) + ".sqlite");
  {
    naim::ControllerStore store(db_path.string());
    store.Initialize();
    RegisterHost(store, "gpu-node", "worker");
    RegisterHost(store, "storage-node", "storage");

    Expect(AdmissionError(store, PlaneWithServices(
               {{"execution_node", "gpu-node"}, {"services", {{"app", "storage-node"}}}}))
               .empty(),
           "plane services may run on a storage host");
    std::cout << "ok: services on a storage host\n";

    const std::string gpu_error = AdmissionError(
        store, PlaneWithServices({{"execution_node", "gpu-node"},
                                  {"worker_nodes", json::array({"storage-node"})}}));
    Expect(gpu_error.find("placement.worker_nodes 'storage-node' runs GPU services") !=
               std::string::npos,
           "a worker on a storage host must be rejected, got: " + gpu_error);
    std::cout << "ok: worker on a storage host rejected\n";

    const std::string missing_error = AdmissionError(
        store, PlaneWithServices(
                   {{"execution_node", "gpu-node"}, {"services", {{"app", "missing-node"}}}}));
    Expect(missing_error == "placement.services 'missing-node' is not registered in naim",
           "an unknown service node must be rejected, got: " + missing_error);
    std::cout << "ok: unknown service node rejected\n";
  }
  fs::remove(db_path);
  return 0;
}
