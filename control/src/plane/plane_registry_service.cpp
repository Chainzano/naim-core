#include "naim/control/plane/plane_registry_service.h"

#include "naim/control/skills/plane_tools_service.h"
#include <memory>
#include <stdexcept>
#include <utility>

#include "naim/control/host/host_assignment_reconciliation_service.h"
#include "naim/control/plane/plane_placement_payload_builder.h"

using nlohmann::json;

namespace naim::controller {

namespace {

json BuildModelRefs(const std::optional<naim::DesiredState>& desired_state) {
  json refs = json::array();
  if (!desired_state.has_value()) {
    return refs;
  }
  if (desired_state->bootstrap_model.has_value()) {
    const auto& model = *desired_state->bootstrap_model;
    refs.push_back({
        {"name", model.model_id},
        {"source_path", model.local_path.value_or("")},
    });
  }
  for (const auto& instance : desired_state->instances) {
    for (const auto& mount : instance.app_model_mounts) {
      const std::string source_path =
          !mount.source_path.empty()
              ? mount.source_path
              : (mount.source_paths.empty() ? "" : mount.source_paths.front());
      if (mount.name.empty() && source_path.empty()) {
        continue;
      }
      refs.push_back({
          {"name", mount.name},
          {"source_path", source_path},
      });
    }
  }
  return refs;
}

}  // namespace

PlaneRegistryService::PlaneRegistryService(
    std::shared_ptr<const PlaneLifecycleSupport> lifecycle_support,
    std::shared_ptr<const PlaneRegistryQuerySupport> query_support,
    const ControlSettings& settings)
    : lifecycle_support_(std::move(lifecycle_support)),
      query_support_(std::move(query_support)),
      settings_(settings) {}

json PlaneRegistryService::BuildPlanesPayload(const std::string& db_path) const {
  if (!lifecycle_support_ || !query_support_) {
    throw std::runtime_error(
        "plane registry service dependencies are not configured");
  }

  naim::ControllerStore store(db_path);
  store.Initialize();
  const HostAssignmentReconciliationService reconciliation_service;

  for (const auto& plane : store.LoadPlanes()) {
    if (plane.state != "deleting" ||
        !lifecycle_support_->CanFinalizeDeletedPlane(store, plane.name)) {
      continue;
    }
    PurgePlaneSkillData(settings_, store.db_path(), plane.name);
    store.DeletePlane(plane.name);
    lifecycle_support_->AppendPlaneEvent(
        store,
        "deleted",
        "plane deleted from controller registry after cleanup convergence",
        nlohmann::json{
            {"plane_name", plane.name},
            {"deleted_generation", plane.generation},
        },
        "");
  }

  json items = json::array();
  for (const auto& plane : store.LoadPlanes()) {
    const auto desired_state = store.LoadDesiredState(plane.name);
    const auto desired_generation = store.LoadDesiredGeneration(plane.name);
    const auto observations = query_support_->FilterHostObservationsForPlane(
        store.LoadHostObservations(),
        plane.name);
    const int effective_applied_generation =
        query_support_->ComputeEffectiveAppliedGeneration(
            plane,
            desired_state,
            desired_generation,
            observations);
    if (effective_applied_generation > plane.applied_generation) {
      store.UpdatePlaneAppliedGeneration(plane.name, effective_applied_generation);
    }
    (void)reconciliation_service.Reconcile(store, plane.name);
    const auto assignments =
        store.LoadHostAssignments(std::nullopt, std::nullopt, plane.name);
    const auto latest_assignments_by_node =
        query_support_->BuildLatestAssignmentsByNode(assignments);
    int failed_assignments = 0;
    int in_flight_assignments = 0;
    for (const auto& [node_name, assignment] : latest_assignments_by_node) {
      (void)node_name;
      if (assignment.status == naim::HostAssignmentStatus::Failed) {
        ++failed_assignments;
      } else if (
          assignment.status == naim::HostAssignmentStatus::Pending ||
          assignment.status == naim::HostAssignmentStatus::Claimed) {
        ++in_flight_assignments;
      }
    }
    items.push_back(json{
        {"name", plane.name},
        {"state", plane.state},
        {"plane_mode", plane.plane_mode},
        {"model_id",
         desired_state.has_value() && desired_state->bootstrap_model.has_value()
             ? json(desired_state->bootstrap_model->model_id)
             : json(nullptr)},
        {"served_model_name",
         desired_state.has_value() && desired_state->bootstrap_model.has_value() &&
                 desired_state->bootstrap_model->served_model_name.has_value()
             ? json(*desired_state->bootstrap_model->served_model_name)
             : json(nullptr)},
        {"model_refs", BuildModelRefs(desired_state)},
        {"parent_plane",
         desired_state.has_value() && !desired_state->parent_plane.empty()
             ? json(desired_state->parent_plane)
             : json(nullptr)},
        {"models",
         desired_state.has_value() && !desired_state->model_members_json.empty()
             ? json::parse(desired_state->model_members_json)
             : json::array()},
        {"generation", plane.generation},
        {"applied_generation", effective_applied_generation},
        {"staged_update", plane.generation > effective_applied_generation},
        {"failed_assignments", failed_assignments},
        {"in_flight_assignments", in_flight_assignments},
        {"rebalance_iteration", plane.rebalance_iteration},
        {"shared_disk_name", plane.shared_disk_name},
        {"control_root", plane.control_root},
        {"created_at", plane.created_at},
        {"placement",
         desired_state.has_value()
             ? PlanePlacementPayloadBuilder(*desired_state).Build()
             : json(nullptr)},
        {"node_count",
         desired_state.has_value() ? json(desired_state->nodes.size())
                                   : json(nullptr)},
        {"instance_count",
         desired_state.has_value() ? json(desired_state->instances.size())
                                   : json(nullptr)},
        {"disk_count",
         desired_state.has_value() ? json(desired_state->disks.size())
                                   : json(nullptr)},
    });
  }

  return json{
      {"service", "naim-controller"},
      {"db_path", db_path},
      {"items", std::move(items)},
  };
}

}  // namespace naim::controller
