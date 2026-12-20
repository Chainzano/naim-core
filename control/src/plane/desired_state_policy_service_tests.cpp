#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/infra/controller_time_support.h"
#include "naim/control/plane/desired_state_policy_service.h"

#include "naim/runtime/runtime_status.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/plane_request_refused.h"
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
  } catch (const naim::PlaneRequestRefused& error) {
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
    RegisterHost(store, "gpu-node", "compute");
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

    // The hostd of gpu-node reports a Vulkan build.
    naim::HostObservation observation;
    observation.node_name = "gpu-node";
    observation.status = naim::HostObservationStatus::Idle;
    observation.heartbeat_at = naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
    naim::GpuTelemetrySnapshot gpu;
    gpu.source = "test";
    gpu.backend = "vulkan";
    observation.gpu_telemetry_json = naim::SerializeGpuTelemetryJson(gpu);
    store.UpsertHostObservation(observation);
    const auto cuda_plane = PlaneWithServices({{"execution_node", "gpu-node"}});
    const std::string backend_error = AdmissionError(store, cuda_plane);
    Expect(backend_error.find("needs GPU backend 'cuda', but hostd on node 'gpu-node' runs "
                              "'vulkan'") != std::string::npos,
           "a CUDA worker on a Vulkan hostd must be rejected, got: " + backend_error);
    auto cpu_plane = cuda_plane;
    cpu_plane["runtime"]["gpu_backend"] = "cpu";
    cpu_plane["worker"].erase("gpu_device");
    const std::string cpu_error = AdmissionError(store, cpu_plane);
    Expect(cpu_error.empty(), "a CPU worker runs on any hostd, got: " + cpu_error);
    auto vulkan_plane = cuda_plane;
    vulkan_plane["runtime"]["gpu_backend_by_node"] = {{"gpu-node", "vulkan"}};
    vulkan_plane["infer"]["backend_images"] = {{"vulkan", "example/infer:vulkan"}};
    vulkan_plane["worker"]["backend_images"] = {{"vulkan", "example/worker:vulkan"}};
    vulkan_plane["worker"]["gpu_device"] = "/dev/dri/renderD128";
    const std::string vulkan_error = AdmissionError(store, vulkan_plane);
    Expect(vulkan_error.empty(),
           "a Vulkan worker on a Vulkan hostd must be accepted, got: " + vulkan_error);
    std::cout << "ok: worker backend checked against the hostd backend\n";
  }
  fs::remove(db_path);
  return 0;
}
