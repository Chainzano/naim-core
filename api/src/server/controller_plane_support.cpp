#include "naim/api/server/controller_plane_support.h"

#include "naim/control/infra/controller_composition_support.h"
#include <memory>

namespace naim::controller::plane_support {

ControllerPrintService CreateControllerPrintService(
    const ControllerRuntimeSupportService& runtime_support_service) {
  return ControllerPrintService(runtime_support_service);
}

BundleCliService CreateBundleCliService(
    const ControllerPrintService& controller_print_service,
    const DesiredStatePolicyService& desired_state_policy_service,
    const ControllerRuntimeSupportService& runtime_support_service,
    const PlaneRealizationService& plane_realization_service,
    const std::string& default_artifacts_root,
    int stale_after_seconds) {
  return BundleCliService(
      controller_print_service,
      desired_state_policy_service,
      plane_realization_service,
      runtime_support_service,
      default_artifacts_root,
      stale_after_seconds);
}

PlaneMutationService CreatePlaneMutationService(
    const BundleCliService& bundle_cli_service,
    PlaneMutationService::MakePlaneServiceFn make_plane_service) {
  return PlaneMutationService({
      [&](std::ostream& out,
          const std::string& db_path,
          const naim::DesiredState& desired_state,
          const std::string& artifacts_root,
          const std::string& source_label,
          std::optional<int> expected_generation) {
        return bundle_cli_service.ApplyDesiredState(
            out, db_path, desired_state, artifacts_root, source_label, true,
            expected_generation);
      },
      std::move(make_plane_service),
      [&](const std::string& db_path,
          const naim::DesiredState& desired_state,
          const std::string& artifacts_root) {
        bundle_cli_service.CheckDesiredState(db_path, desired_state, artifacts_root);
      },
  });
}

PlaneHttpService CreatePlaneHttpService(
    const ControllerRequestSupport& request_support,
    const PlaneMutationService& plane_mutation_service,
    const PlaneRegistryService& plane_registry_service,
    const ControllerStateService& controller_state_service,
    const PlaneSkillCatalogService& plane_skill_catalog_service,
    const KnowledgeVaultHttpService& knowledge_vault_http_service,
    const DashboardService& dashboard_service,
    int stale_after_seconds) {
  return PlaneHttpService(PlaneHttpSupport(
      request_support,
      plane_mutation_service,
      plane_registry_service,
      controller_state_service,
      dashboard_service,
      stale_after_seconds,
      [&knowledge_vault_http_service](
          const std::string& db_path,
          const naim::controller::RoutedRequest& request,
          const std::string& plane_name) -> std::optional<HttpResponse> {
        naim::ControllerStore store(db_path);
        store.Initialize();
        const auto desired_state = store.LoadDesiredState(plane_name);
        if (!desired_state.has_value()) {
          return std::nullopt;
        }
        return knowledge_vault_http_service.HandlePlaneRequest(
            db_path,
            request,
            *desired_state,
            plane_name);
      }),
      plane_skill_catalog_service);
}

PlaneService CreatePlaneService(
    const std::string& db_path,
    const ControllerPrintService& controller_print_service,
    const DesiredStatePolicyService& desired_state_policy_service,
    const PlaneRealizationService& plane_realization_service,
    const std::string& default_artifacts_root) {
  auto state_presentation_support =
      std::make_shared<ControllerPlaneStatePresentationSupport>(controller_print_service);
  auto lifecycle_support = std::make_shared<ControllerPlaneLifecycleSupport>(
      desired_state_policy_service,
      plane_realization_service,
      default_artifacts_root);
  return PlaneService(
      db_path,
      std::move(state_presentation_support),
      std::move(lifecycle_support));
}

HostRegistryService CreateHostRegistryService(const std::string& db_path) {
  return HostRegistryService(
      db_path,
      [](naim::ControllerStore& store,
         const std::string& event_type,
         const std::string& message,
         const nlohmann::json& payload,
         const std::string& node_name,
         const std::string& severity) {
        composition_support::AppendControllerEvent(
            store,
            "host-registry",
            event_type,
            message,
            payload,
            "",
            node_name,
            "",
            std::nullopt,
            std::nullopt,
            severity);
      });
}

}  // namespace naim::controller::plane_support
