#pragma once

#include <map>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/read_model/read_model_service.h"
#include "naim/control/read_model/state_aggregate_loader.h"
#include "naim/control/scheduler/scheduler_view_service.h"
#include "naim/control/telemetry/telemetry_live_store.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

class ReadModelHttpSupport final {
 public:
  ReadModelHttpSupport(
      const naim::controller::ReadModelService& read_model_service,
      const SchedulerViewService& scheduler_view_service,
      const naim::controller::StateAggregateLoader& state_aggregate_loader,
      int stale_after_seconds,
      const TelemetryLiveStore& telemetry);

  HttpResponse build_json_response(
      int status_code,
      const nlohmann::json& payload,
      const std::map<std::string, std::string>& headers) const;
  std::optional<std::string> find_query_string(
      const HttpRequest& request,
      const std::string& key) const;
  std::optional<int> find_query_int(
      const HttpRequest& request,
      const std::string& key) const;
  int default_stale_after_seconds() const;
  const naim::controller::ReadModelService* read_model_service() const;
  const SchedulerViewService* scheduler_view_service() const;
  const TelemetryLiveStore& telemetry() const { return telemetry_; }
  RolloutActionsViewData load_rollout_actions_view_data(
      const std::string& db_path,
      const std::optional<std::string>& node_name,
      const std::optional<std::string>& plane_name) const;
  RebalancePlanViewData load_rebalance_plan_view_data(
      const std::string& db_path,
      const std::optional<std::string>& node_name,
      int view_stale_after_seconds,
      const std::optional<std::string>& plane_name) const;

 private:
  const naim::controller::ReadModelService& read_model_service_;
  const SchedulerViewService& scheduler_view_service_;
  const naim::controller::StateAggregateLoader& state_aggregate_loader_;
  int stale_after_seconds_;
  const TelemetryLiveStore& telemetry_;
};

}  // namespace naim::controller
