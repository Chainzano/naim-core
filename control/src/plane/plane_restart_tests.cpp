#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "default_settings.h"
#include "naim/control/plane/plane_service.h"
#include "naim/control/plane/plane_start_refused.h"
#include "naim/state/desired_state_v2_model_members.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/sqlite_store.h"

namespace {

namespace fs = std::filesystem;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

// Records the lifecycle events. A failure is one step of the start.
class RestartLifecycle final : public naim::controller::PlaneLifecycleSupport {
 public:
  void PrepareDesiredState(naim::ControllerStore&, naim::DesiredState* state) const override {
    if (failure == "check" && state->parent_plane.empty()) {
      throw std::invalid_argument("no GPU is free");
    }
  }
  void AppendPlaneEvent(naim::ControllerStore&, const std::string& type, const std::string&,
                        const nlohmann::json&, const std::string&) const override {
    events.push_back(type);
  }
  bool CanFinalizeDeletedPlane(naim::ControllerStore&, const std::string&) const override {
    return false;
  }
  std::optional<naim::HostAssignment> FindLatestHostAssignmentForPlane(
      const std::vector<naim::HostAssignment>&, const std::string&) const override {
    return std::nullopt;
  }
  std::vector<naim::HostAssignment> BuildStartAssignments(
      const naim::DesiredState&, const std::string&, int,
      const std::vector<naim::NodeAvailabilityOverride>&,
      const std::vector<naim::HostObservation>&,
      const naim::SchedulingPolicyReport&) const override {
    if (failure == "plan") {
      throw std::runtime_error("the plan failed");
    }
    return {};
  }
  std::vector<naim::HostAssignment> BuildStopAssignments(
      const naim::DesiredState&, int, const std::string&,
      const std::vector<naim::NodeAvailabilityOverride>&) const override {
    return {};
  }
  std::vector<naim::HostAssignment> BuildDeleteAssignments(
      const naim::DesiredState&, int, const std::string&) const override {
    return {};
  }
  std::string DefaultArtifactsRoot() const override { return "/tmp/artifacts"; }

  std::string failure;
  mutable std::vector<std::string> events;
};

}  // namespace

int plane_restart_tests() {
  const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path db_path =
      fs::temp_directory_path() / ("naim-plane-restart-" + std::to_string(suffix) + ".sqlite");
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  naim::DesiredState desired;
  desired.plane_name = "demo";
  store.ReplaceDesiredState(desired, 2);
  const auto state = [&]() { return store.LoadPlane("demo")->state; };
  const auto lifecycle = std::make_shared<RestartLifecycle>();
  const naim::controller::PlaneService service(db_path.string(), nullptr, lifecycle,
                                                 naim::test::kDefaultSettings.control);

  Expect(service.StartPlane(std::cout, "demo") == 0 && state() == "running", "the plane runs");
  lifecycle->events.clear();
  Expect(service.RestartPlane(std::cout, "demo") == 0 && state() == "running",
         "the plane runs again");
  Expect(lifecycle->events == std::vector<std::string>({"stopped", "started"}),
         "a restart is a stop and then a start");

  for (const auto& [failure, reason] :
       std::vector<std::pair<std::string, std::string>>{{"check", "no GPU is free"},
                                                        {"plan", "the plan failed"}}) {
    lifecycle->failure = "";
    (void)service.StartPlane(std::cout, "demo");
    lifecycle->failure = failure;
    std::string refused;
    try {
      (void)service.RestartPlane(std::cout, "demo");
    } catch (const naim::controller::PlaneStartRefused& error) {
      refused = error.what();
    }
    Expect(refused == reason, failure + ": the restart gives the reason of the start");
    Expect(state() == "stopped", failure + ": the plane is stopped");
  }

  // The model of the plane can start, but the plane cannot.
  lifecycle->failure = "";
  const nlohmann::json model{
      {"source", {{"type", "local"}, {"path", "/models/demo"}}},
      {"materialization", {{"mode", "reference"}, {"local_path", "/models/demo"}}},
      {"served_model_name", "demo"}};
  const nlohmann::json pair{
      {"version", 2},
      {"plane_name", "pair"},
      {"plane_mode", "llm"},
      {"model", model},
      {"runtime", {{"engine", "vllm"}, {"distributed_backend", "mp"}, {"workers", 1}}},
      {"models", nlohmann::json::array({{{"name", "planner"}, {"model", model}}})}};
  store.ReplaceDesiredState(naim::DesiredStateV2Renderer::Render(pair), 1);
  for (const auto& member : naim::DeriveModelMemberDesiredStatesV2(pair)) {
    store.ReplaceDesiredState(naim::DesiredStateV2Renderer::Render(member), 1);
  }
  const auto state_of = [&](const std::string& name) { return store.LoadPlane(name)->state; };
  (void)service.StartPlane(std::cout, "pair");
  Expect(state_of("pair--planner") == "running", "the model runs");
  lifecycle->events.clear();
  lifecycle->failure = "check";
  bool refused = false;
  try {
    (void)service.RestartPlane(std::cout, "pair");
  } catch (const naim::controller::PlaneStartRefused&) {
    refused = true;
  }
  Expect(refused && state_of("pair") == "stopped" && state_of("pair--planner") == "stopped",
         "a refused restart also stops the models of the plane");
  Expect(lifecycle->events ==
             std::vector<std::string>({"stopped", "stopped", "started", "stopped"}),
         "the model started before the plane was refused");

  bool unknown = false;
  try {
    (void)service.RestartPlane(std::cout, "other");
  } catch (const naim::controller::PlaneStartRefused&) {
    throw std::runtime_error("an unknown plane was not stopped");
  } catch (const std::runtime_error&) {
    unknown = true;
  }
  Expect(unknown, "an unknown plane cannot restart");
  std::error_code error;
  fs::remove(db_path, error);
  std::cout << "plane_restart_tests passed\n";
  return 0;
}
