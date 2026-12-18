#pragma once

#include <optional>
#include <string>
#include <vector>

#include "naim/control/observation/plane_observation_matcher.h"
#include "naim/control/plane/desired_state_policy_service.h"
#include "naim/control/plane/dashboard_service.h"
#include "naim/control/scheduler/scheduler_domain_service.h"
#include "naim/control/scheduler/scheduler_view_service.h"

#include "naim/state/models.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

class StateAggregateLoader {
 public:
  StateAggregateLoader(
      const SchedulerDomainService& scheduler_domain_service,
      const SchedulerViewService& scheduler_view_service,
      int maximum_rebalance_iterations);

  RolloutActionsViewData LoadRolloutActionsViewData(
      const std::string& db_path,
      const std::optional<std::string>& node_name,
      const std::optional<std::string>& plane_name) const;

  RebalancePlanViewData LoadRebalancePlanViewData(
      const std::string& db_path,
      const std::optional<std::string>& node_name,
      int stale_after_seconds,
      const std::optional<std::string>& plane_name) const;

  StateAggregateViewData LoadStateAggregateViewData(
      const std::string& db_path,
      int stale_after_seconds,
      const std::optional<std::string>& plane_name = std::nullopt) const;

 private:
  SchedulerRuntimeView LoadSchedulerRuntimeView(
      naim::ControllerStore& store,
      const std::optional<naim::DesiredState>& desired_state) const;
  std::optional<naim::DesiredState> BuildEffectiveDesiredStateForReadModel(
      naim::ControllerStore& store,
      const std::optional<naim::DesiredState>& desired_state) const;

  const SchedulerDomainService& scheduler_domain_service_;
  const SchedulerViewService& scheduler_view_service_;
  PlaneObservationMatcher plane_observation_matcher_;
  DesiredStatePolicyService desired_state_policy_service_;
  int maximum_rebalance_iterations_ = 1;
};

}  // namespace naim::controller
