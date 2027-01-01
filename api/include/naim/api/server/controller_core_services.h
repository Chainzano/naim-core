#pragma once

#include "naim/api/server/controller_component_defaults.h"
#include "naim/control/bundle/bundle_cli_service.h"
#include "naim/control/infra/controller_event_service.h"
#include "naim/control/infra/controller_print_service.h"
#include "naim/control/infra/controller_request_support.h"
#include "naim/control/infra/controller_runtime_support_service.h"
#include "naim/control/plane/desired_state_policy_service.h"
#include "naim/control/plane/plane_realization_service.h"
#include "naim/control/plane/plane_service.h"
#include "naim/control/read_model/read_model_service.h"
#include "naim/control/read_model/state_aggregate_loader.h"
#include "naim/control/scheduler/assignment_orchestration_service.h"
#include "naim/control/scheduler/scheduler_domain_service.h"
#include "naim/control/scheduler/scheduler_view_service.h"
#include "naim/control/settings/control_settings.h"

namespace naim::controller {

// The services without a state that the parts of one control node share. The
// settings must live longer.
class ControllerCoreServices final {
 public:
  explicit ControllerCoreServices(const ControlSettings& settings,
                                  const TelemetryLiveStore* telemetry = nullptr);
  ControllerCoreServices(const ControllerCoreServices&) = delete;
  ControllerCoreServices& operator=(const ControllerCoreServices&) = delete;

  PlaneService MakePlaneService(const std::string& db_path) const;

  // A member can use the members above it.
  const ControlSettings& settings;
  const ControllerComponentDefaults defaults;
  const ControllerRequestSupport request_support;
  const ControllerRuntimeSupportService runtime_support;
  const ControllerEventService events;
  const DesiredStatePolicyService desired_state_policy;
  const PlaneRealizationService realization;
  const ControllerPrintService print;
  const BundleCliService bundles;
  const ReadModelService read_model;
  const SchedulerViewService scheduler_view;
  const SchedulerDomainService scheduler_domain;
  const StateAggregateLoader aggregates;
  const AssignmentOrchestrationService assignments;
};

}  // namespace naim::controller
