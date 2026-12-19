#include "naim/api/read_model/read_model_http_service.h"

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <utility>

#include "naim/api/http/route_actions.h"
#include "naim/control/telemetry/telemetry_live_store.h"

namespace naim::controller {

using nlohmann::json;

ReadModelHttpService::ReadModelHttpService(ReadModelHttpSupport support)
    : support_(std::move(support)),
      campus_service_(std::make_unique<naim::controller::CampusService>()) {}

std::optional<HttpResponse> ReadModelHttpService::HandleRequest(
    const std::string& db_path,
    const naim::controller::RoutedRequest& request) const {
  static const naim::controller::RouteActions<Action> actions{
      {"campus.read", &ReadModelHttpService::Campus},
      {"nodes.assignments", &ReadModelHttpService::HostAssignments},
      {"nodes.observations", &ReadModelHttpService::HostObservations},
      {"system.telemetry.snapshot", &ReadModelHttpService::TelemetrySnapshot},
      {"system.telemetry.health", &ReadModelHttpService::TelemetryHealth},
      {"system.telemetry.metrics", &ReadModelHttpService::TelemetryMetrics},
      {"nodes.health", &ReadModelHttpService::HostHealth},
      {"nodes.disks", &ReadModelHttpService::DiskState},
      {"scheduler.actions", &ReadModelHttpService::RolloutActions},
      {"scheduler.plan", &ReadModelHttpService::RebalancePlan},
      {"events.list", &ReadModelHttpService::Events},
  };
  const auto* action = actions.Find(request);
  if (action == nullptr) {
    return actions.HasPath(request)
               ? std::optional(support_.build_json_response(
                     405, json{{"status", "method_not_allowed"}}, {}))
               : std::nullopt;
  }
  try {
    return (this->**action)(db_path, request.http());
  } catch (const std::exception& error) {
    return support_.build_json_response(500,
                                        json{{"status", "internal_error"},
                                             {"message", error.what()},
                                             {"path", request.http().path}},
                                        {});
  }
}

const naim::controller::ReadModelService& ReadModelHttpService::ReadModel() const {
  if (support_.read_model_service() == nullptr) {
    throw std::runtime_error("read model service is not configured");
  }
  return *support_.read_model_service();
}

const SchedulerViewService& ReadModelHttpService::SchedulerView() const {
  if (support_.scheduler_view_service() == nullptr) {
    throw std::runtime_error("scheduler view service is not configured");
  }
  return *support_.scheduler_view_service();
}

HttpResponse ReadModelHttpService::Campus(const std::string& db_path,
                                          const HttpRequest& request) const {
  std::optional<std::int64_t> since;
  int stale_after = support_.default_stale_after_seconds();
  try {
    if (const auto value = support_.find_query_string(request, "since"); value.has_value()) {
      std::size_t parsed = 0;
      since = std::stoll(*value, &parsed);
      if (parsed != value->size() || *since < 0) {
        throw std::invalid_argument("since");
      }
    }
    stale_after = support_.find_query_int(request, "stale_after").value_or(stale_after);
    if (stale_after < 0) {
      throw std::invalid_argument("stale_after");
    }
  } catch (const std::exception&) {
    return support_.build_json_response(
        400,
        json{{"status", "bad_request"},
             {"message", "since and stale_after must be non-negative integers"}},
        {});
  }
  return support_.build_json_response(
      200,
      campus_service_->BuildPayload(db_path, stale_after, since,
                                    support_.find_query_string(request, "epoch")),
      {});
}

HttpResponse ReadModelHttpService::HostAssignments(const std::string& db_path,
                                                   const HttpRequest& request) const {
  return support_.build_json_response(
      200,
      ReadModel().BuildHostAssignmentsPayload(
          db_path,
          support_.find_query_string(request, "node")),
      {});
}

HttpResponse ReadModelHttpService::HostObservations(const std::string& db_path,
                                                    const HttpRequest& request) const {
  return support_.build_json_response(
      200,
      ReadModel().BuildHostObservationsPayload(
          db_path,
          support_.find_query_string(request, "node"),
          support_.find_query_string(request, "plane"),
          support_.find_query_int(request, "stale_after")
              .value_or(support_.default_stale_after_seconds())),
      {});
}

HttpResponse ReadModelHttpService::TelemetrySnapshot(const std::string&,
                                                     const HttpRequest& request) const {
  return support_.build_json_response(
      200,
      naim::controller::TelemetryLiveStore::Instance().BuildSnapshot(
          support_.find_query_string(request, "plane"),
          support_.find_query_int(request, "history_seconds").value_or(0)),
      {});
}

HttpResponse ReadModelHttpService::TelemetryHealth(const std::string&,
                                                   const HttpRequest& request) const {
  return support_.build_json_response(
      200,
      naim::controller::TelemetryLiveStore::Instance().BuildHealth(
          support_.find_query_string(request, "plane")),
      {});
}

HttpResponse ReadModelHttpService::TelemetryMetrics(const std::string&,
                                                    const HttpRequest& request) const {
  HttpResponse response;
  response.status_code = 200;
  response.content_type = "text/plain; version=0.0.4; charset=utf-8";
  response.body =
      naim::controller::TelemetryLiveStore::Instance().BuildOpenMetrics(
          support_.find_query_string(request, "plane"));
  return response;
}

HttpResponse ReadModelHttpService::HostHealth(const std::string& db_path,
                                              const HttpRequest& request) const {
  return support_.build_json_response(
      200,
      ReadModel().BuildHostHealthPayload(
          db_path,
          support_.find_query_string(request, "node"),
          support_.find_query_int(request, "stale_after")
              .value_or(support_.default_stale_after_seconds())),
      {});
}

HttpResponse ReadModelHttpService::DiskState(const std::string& db_path,
                                             const HttpRequest& request) const {
  return support_.build_json_response(
      200,
      ReadModel().BuildDiskStatePayload(
          db_path,
          support_.find_query_string(request, "node"),
          support_.find_query_string(request, "plane")),
      {});
}

HttpResponse ReadModelHttpService::RolloutActions(const std::string& db_path,
                                                  const HttpRequest& request) const {
  return support_.build_json_response(
      200,
      SchedulerView().BuildRolloutActionsPayload(
          support_.load_rollout_actions_view_data(
              db_path,
              support_.find_query_string(request, "node"),
              support_.find_query_string(request, "plane"))),
      {});
}

HttpResponse ReadModelHttpService::RebalancePlan(const std::string& db_path,
                                                 const HttpRequest& request) const {
  return support_.build_json_response(
      200,
      SchedulerView().BuildRebalancePlanPayload(
          support_.load_rebalance_plan_view_data(
              db_path,
              support_.find_query_string(request, "node"),
              support_.find_query_int(request, "stale_after")
                  .value_or(support_.default_stale_after_seconds()),
              support_.find_query_string(request, "plane"))),
      {});
}

HttpResponse ReadModelHttpService::Events(const std::string& db_path,
                                          const HttpRequest& request) const {
  return support_.build_json_response(
      200,
      ReadModel().BuildEventsPayload(
          db_path,
          support_.find_query_string(request, "plane"),
          support_.find_query_string(request, "node"),
          support_.find_query_string(request, "worker"),
          support_.find_query_string(request, "category"),
          support_.find_query_int(request, "limit").value_or(100)),
      {});
}

}  // namespace naim::controller
