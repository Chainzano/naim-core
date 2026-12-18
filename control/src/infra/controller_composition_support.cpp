#include "naim/control/infra/controller_composition_support.h"

#include "naim/control/observation/plane_observation_matcher.h"
#include "naim/state/state_json.h"

#include <iostream>

namespace naim::controller::composition_support {

namespace {

using nlohmann::json;

std::string SerializeEventPayload(const json &payload) {
  return payload.dump();
}

bool ObservationBlocksPlaneDeletion(const naim::HostObservation &observation,
                                    const std::string &plane_name) {
  if (!ObservationMatchesPlane(observation, plane_name)) {
    return false;
  }
  const bool settled =
      observation.status == naim::HostObservationStatus::Idle ||
      observation.status == naim::HostObservationStatus::Applied;
  if (!settled) {
    return true;
  }
  if (observation.observed_state_json.empty()) {
    return observation.status != naim::HostObservationStatus::Idle;
  }
  try {
    const auto observed_state =
        naim::DeserializeDesiredStateJson(observation.observed_state_json);
    for (const auto &disk : observed_state.disks) {
      if (disk.plane_name == plane_name) {
        return true;
      }
    }
    for (const auto &instance : observed_state.instances) {
      if (instance.plane_name == plane_name) {
        return true;
      }
    }
    return false;
  } catch (const std::exception &) {
    return true;
  }
}

bool HasBlockingPlaneObservations(
    const std::vector<naim::HostObservation> &observations,
    const std::string &plane_name) {
  return std::any_of(
      observations.begin(), observations.end(), [&](const auto &observation) {
        return ObservationBlocksPlaneDeletion(observation, plane_name);
      });
}

} // namespace

std::string Trim(const std::string &value) {
  std::size_t start = 0;
  while (start < value.size() &&
         std::isspace(static_cast<unsigned char>(value[start])) != 0) {
    ++start;
  }
  std::size_t end = value.size();
  while (end > start &&
         std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
    --end;
  }
  return value.substr(start, end - start);
}

void AppendControllerEvent(
    naim::ControllerStore &store, const std::string &category,
    const std::string &event_type, const std::string &message,
    const json &payload, const std::string &plane_name,
    const std::string &node_name, const std::string &worker_name,
    const std::optional<int> &assignment_id,
    const std::optional<int> &rollout_action_id, const std::string &severity) {
  store.AppendEvent(naim::EventRecord{
      0,
      plane_name,
      node_name,
      worker_name,
      assignment_id,
      rollout_action_id,
      category,
      event_type,
      severity,
      message,
      SerializeEventPayload(payload),
      "",
  });
}

std::vector<naim::RuntimeProcessStatus>
ParseInstanceRuntimeStatuses(const naim::HostObservation &observation) {
  if (observation.instance_runtime_json.empty()) {
    return {};
  }
  return naim::DeserializeRuntimeStatusListJson(
      observation.instance_runtime_json);
}

bool ObservationMatchesPlane(const naim::HostObservation &observation,
                             const std::string &plane_name) {
  const naim::controller::PlaneObservationMatcher plane_observation_matcher;
  return plane_observation_matcher.ObservationMatchesPlane(observation,
                                                           plane_name);
}

std::vector<naim::HostObservation> FilterHostObservationsForPlane(
    const std::vector<naim::HostObservation> &observations,
    const std::string &plane_name) {
  const naim::controller::PlaneObservationMatcher plane_observation_matcher;
  return plane_observation_matcher.FilterHostObservationsForPlane(observations,
                                                                  plane_name);
}

bool CanFinalizeDeletedPlane(naim::ControllerStore &store,
                             const std::string &plane_name) {
  const auto pending_assignments = store.LoadHostAssignments(
      std::nullopt, naim::HostAssignmentStatus::Pending, plane_name);
  const auto claimed_assignments = store.LoadHostAssignments(
      std::nullopt, naim::HostAssignmentStatus::Claimed, plane_name);
  if (!pending_assignments.empty() || !claimed_assignments.empty()) {
    return false;
  }
  return !HasBlockingPlaneObservations(store.LoadHostObservations(),
                                       plane_name);
}

} // namespace naim::controller::composition_support
