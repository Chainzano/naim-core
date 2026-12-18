#include "naim/control/infra/controller_composition_support.h"
#include "naim/state/state_json.h"

#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

namespace {

void Expect(bool condition, const std::string &message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

} // namespace

int controller_composition_support_tests() {
  const auto suffix =
      std::chrono::steady_clock::now().time_since_epoch().count();
  const std::filesystem::path db_path =
      std::filesystem::temp_directory_path() /
      ("naim-controller-composition-tests-" + std::to_string(suffix) +
       ".sqlite");
  std::error_code error;
  std::filesystem::remove(db_path, error);
  {
    naim::ControllerStore store(db_path.string());
    store.Initialize();

    naim::HostObservation observation;
    observation.node_name = "node-a";
    observation.plane_name = "plane-delete";
    observation.status = naim::HostObservationStatus::Applied;

    naim::DesiredState observed_state;
    observed_state.plane_name = "";
    naim::InstanceSpec other_instance;
    other_instance.name = "other-app";
    other_instance.plane_name = "other-plane";
    observed_state.instances.push_back(other_instance);
    observation.observed_state_json =
        naim::SerializeDesiredStateJson(observed_state);
    store.UpsertHostObservation(observation);
    Expect(
        naim::controller::composition_support::CanFinalizeDeletedPlane(
            store, "plane-delete"),
        "an applied cleanup observation without plane resources must allow deletion");

    naim::InstanceSpec target_instance;
    target_instance.name = "target-app";
    target_instance.plane_name = "plane-delete";
    observed_state.instances.push_back(target_instance);
    observation.observed_state_json =
        naim::SerializeDesiredStateJson(observed_state);
    store.UpsertHostObservation(observation);
    Expect(
        !naim::controller::composition_support::CanFinalizeDeletedPlane(
            store, "plane-delete"),
        "an applied observation with plane resources must block deletion");

    observation.status = naim::HostObservationStatus::Applying;
    observed_state.instances.pop_back();
    observation.observed_state_json =
        naim::SerializeDesiredStateJson(observed_state);
    store.UpsertHostObservation(observation);
    Expect(
        !naim::controller::composition_support::CanFinalizeDeletedPlane(
            store, "plane-delete"),
        "an applying cleanup observation must block deletion");

    observation.status = naim::HostObservationStatus::Applied;
    observation.observed_state_json.clear();
    store.UpsertHostObservation(observation);
    Expect(
        !naim::controller::composition_support::CanFinalizeDeletedPlane(
            store, "plane-delete"),
        "an applied cleanup observation without state evidence must block deletion");
  }
  std::filesystem::remove(db_path, error);
  return 0;
}
