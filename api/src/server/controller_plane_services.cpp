#include "naim/api/server/controller_plane_services.h"

#include <memory>
#include <utility>

#include "naim/control/infra/controller_composition_support.h"
#include "naim/control/skills/plane_skill_runner_client.h"
#include "naim/control/skills/skill_runner_client.h"

namespace naim::controller {

namespace {

// The folder of the files of a plane.
auto ArtifactsRoot(const ControllerCoreServices& core) {
  return [&core](const std::string& db_path, const std::string& plane_name,
                 const std::string& fallback) {
    return core.defaults.ResolvePlaneArtifactsRoot(db_path, plane_name, fallback);
  };
}

}  // namespace

ControllerPlaneServices::ControllerPlaneServices(const ControllerCoreServices& core)
    : knowledge_vault(core.settings),
      mutation(MutationDeps(core), core.settings.node_names),
      skill_catalog(mutation, ArtifactsRoot(core)),
      skills_factory(mutation, ArtifactsRoot(core), core.settings.node_names,
                     ConfiguredSkillRunner(core.settings.skills),
                     [&nodes = core.settings.node_names](const std::string& db_path,
                                                         const std::string& plane_name) {
                       return PlaneSkillRunnerCall(nodes, db_path, plane_name);
                     }),
      state(core.settings, StateDeps()),
      registry(std::make_shared<ControllerPlaneLifecycleSupport>(
                   core.desired_state_policy, core.realization,
                   core.defaults.DefaultArtifactsRoot()),
               std::make_shared<ControllerPlaneRegistryQuerySupport>(core.runtime_support),
               core.settings),
      dashboard(DashboardDeps(core), core.settings) {}

PlaneMutationService::Deps ControllerPlaneServices::MutationDeps(
    const ControllerCoreServices& core) {
  return {
      [&core](std::ostream& out, const std::string& db_path, const DesiredState& desired_state,
              const std::string& artifacts_root, const std::string& source_label,
              std::optional<int> expected_generation) {
        return core.bundles.ApplyDesiredState(out, db_path, desired_state, artifacts_root,
                                              source_label, true, expected_generation);
      },
      [&core](const std::string& db_path) { return core.MakePlaneService(db_path); },
      [&core](const std::string& db_path, const DesiredState& desired_state,
              const std::string& artifacts_root) {
        core.bundles.CheckDesiredState(db_path, desired_state, artifacts_root);
      },
  };
}

ControllerStateService::Deps ControllerPlaneServices::StateDeps() {
  return {
      [](ControllerStore& store, const std::string& plane_name) {
        return composition_support::CanFinalizeDeletedPlane(store, plane_name);
      },
      [](ControllerStore& store, const std::string& category, const std::string& event_type,
         const std::string& message, const nlohmann::json& payload,
         const std::string& plane_name) {
        composition_support::AppendControllerEvent(store, category, event_type, message, payload,
                                                   plane_name);
      },
  };
}

DashboardService::Deps ControllerPlaneServices::DashboardDeps(const ControllerCoreServices& core) {
  const auto* runtime = &core.runtime_support;
  return {
      &core.aggregates,
      [&core](const EventRecord& event) { return core.read_model.BuildEventPayloadItem(event); },
      [runtime](const std::vector<NodeAvailabilityOverride>& overrides) {
        return runtime->BuildAvailabilityOverrideMap(overrides);
      },
      [runtime](const std::map<std::string, NodeAvailabilityOverride>& overrides,
                const std::string& node_name) {
        return runtime->ResolveNodeAvailability(overrides, node_name);
      },
      [runtime](const std::string& heartbeat_at) {
        return runtime->HeartbeatAgeSeconds(heartbeat_at);
      },
      [runtime](const std::optional<long long>& age_seconds, int stale_after_seconds) {
        return runtime->HealthFromAge(age_seconds, stale_after_seconds);
      },
      [runtime](const HostObservation& observation) {
        return runtime->ParseRuntimeStatus(observation);
      },
      [runtime](const HostObservation& observation) {
        return runtime->ParseInstanceRuntimeStatuses(observation);
      },
      [runtime](const HostObservation& observation) {
        return runtime->ParseGpuTelemetry(observation);
      },
  };
}

}  // namespace naim::controller
