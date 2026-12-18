#include "naim/control/infra/controller_composition_support.h"
#include "naim/state/state_json.h"

#include <chrono>
#include <filesystem>
#include <iostream>
#include <sstream>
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
  std::ostringstream captured_errors;
  auto *original_error_buffer = std::cerr.rdbuf(captured_errors.rdbuf());
  const auto internal =
      naim::controller::composition_support::BuildJsonResponse(
          500,
          nlohmann::json{
              {"status", "internal_error"},
              {"message", "database path /secret/controller.sqlite failed"},
              {"details", "sqlite internal details"},
          },
          {});
  std::cerr.rdbuf(original_error_buffer);
  const auto internal_payload = nlohmann::json::parse(internal.body);
  Expect(internal_payload.at("error").at("message") == "Internal Server Error",
         "HTTP 500 responses must use a generic public message");
  Expect(internal.body.find("/secret/controller.sqlite") == std::string::npos &&
             internal.body.find("sqlite internal details") == std::string::npos,
         "HTTP 500 responses must not expose internal exception details");
  Expect(captured_errors.str().find(
             "database path /secret/controller.sqlite failed") !=
             std::string::npos,
         "internal logs must retain the private server error detail");

  captured_errors.str("");
  captured_errors.clear();
  original_error_buffer = std::cerr.rdbuf(captured_errors.rdbuf());
  const auto nested_internal =
      naim::controller::composition_support::BuildJsonResponse(
          502,
          nlohmann::json{
              {"status", "error"},
              {"error",
               {{"code", "upstream_invalid_response"},
                {"message", "execute_session: upstream response failed"}}},
          },
          {});
  std::cerr.rdbuf(original_error_buffer);
  Expect(
      nlohmann::json::parse(nested_internal.body).at("error").at("message") ==
          "Bad Gateway",
      "nested HTTP 502 responses must keep a generic public message");
  Expect(captured_errors.str().find(
             "execute_session: upstream response failed") != std::string::npos,
         "internal logs must retain nested server error details");

  const auto bad_request =
      naim::controller::composition_support::BuildJsonResponse(
          400,
          nlohmann::json{{"status", "bad_request"},
                         {"message", "field is required"}},
          {});
  Expect(nlohmann::json::parse(bad_request.body).at("error").at("message") ==
             "field is required",
         "client-correctable 4xx details should remain visible");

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
