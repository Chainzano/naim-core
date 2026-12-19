#pragma once

#include "naim/api/knowledge/knowledge_vault_http_service.h"
#include "naim/api/server/controller_core_services.h"
#include "naim/control/plane/controller_state_service.h"
#include "naim/control/plane/dashboard_service.h"
#include "naim/control/plane/plane_mutation_service.h"
#include "naim/control/plane/plane_registry_service.h"
#include "naim/control/skills/plane_skill_catalog_service.h"
#include "naim/control/skills/skills_factory_service.h"

namespace naim::controller {

// The services of one control node that read and change planes.
class ControllerPlaneServices final {
 public:
  explicit ControllerPlaneServices(const ControllerCoreServices& core);
  ControllerPlaneServices(const ControllerPlaneServices&) = delete;
  ControllerPlaneServices& operator=(const ControllerPlaneServices&) = delete;

  // A member can use the members above it.
  const KnowledgeVaultHttpService knowledge_vault;
  const PlaneMutationService mutation;
  const PlaneSkillCatalogService skill_catalog;
  const SkillsFactoryService skills_factory;
  const ControllerStateService state;
  const PlaneRegistryService registry;
  const DashboardService dashboard;

 private:
  static PlaneMutationService::Deps MutationDeps(const ControllerCoreServices& core);
  static ControllerStateService::Deps StateDeps();
  static DashboardService::Deps DashboardDeps(const ControllerCoreServices& core);
};

}  // namespace naim::controller
