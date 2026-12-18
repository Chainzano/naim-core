#include "naim/api/read_model/read_model_http_service.h"

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <utility>

#include "naim/control/telemetry/telemetry_live_store.h"

using nlohmann::json;

ReadModelHttpService::ReadModelHttpService(ReadModelHttpSupport support)
    : support_(std::move(support)),
      campus_service_(std::make_unique<naim::controller::CampusService>()) {}

HttpResponse ReadModelHttpService::HandleCampus(const std::string& db_path,
                                                const HttpRequest& request) const {
  if (request.method != "GET") {
    return support_.build_json_response(405, json{{"status", "method_not_allowed"}}, {});
  }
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
  try {
    return support_.build_json_response(
        200,
        campus_service_->BuildPayload(db_path, stale_after, since,
                                      support_.find_query_string(request, "epoch")),
        {});
  } catch (const std::exception& error) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"}, {"message", error.what()}, {"path", request.path}},
        {});
  }
}

std::optional<HttpResponse> ReadModelHttpService::HandleRequest(
    const std::string& db_path,
    const HttpRequest& request) const {
  if (request.path == "/api/v1/campus") {
    return HandleCampus(db_path, request);
  }

  if (request.path == "/api/v1/host-assignments") {
    if (request.method != "GET") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    try {
      if (support_.read_model_service() == nullptr) {
        throw std::runtime_error("read model service is not configured");
      }
      return support_.build_json_response(
          200,
          support_.read_model_service()->BuildHostAssignmentsPayload(
              db_path,
              support_.find_query_string(request, "node")),
          {});
    } catch (const std::exception& error) {
      return support_.build_json_response(
          500,
          json{{"status", "internal_error"},
               {"message", error.what()},
               {"path", request.path}},
          {});
    }
  }

  if (request.path == "/api/v1/host-observations") {
    if (request.method != "GET") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    try {
      if (support_.read_model_service() == nullptr) {
        throw std::runtime_error("read model service is not configured");
      }
      return support_.build_json_response(
          200,
          support_.read_model_service()->BuildHostObservationsPayload(
              db_path,
              support_.find_query_string(request, "node"),
              support_.find_query_string(request, "plane"),
              support_.find_query_int(request, "stale_after")
                  .value_or(support_.default_stale_after_seconds())),
          {});
    } catch (const std::exception& error) {
      return support_.build_json_response(
          500,
          json{{"status", "internal_error"},
               {"message", error.what()},
               {"path", request.path}},
          {});
    }
  }

  if (request.path == "/api/v1/telemetry/snapshot") {
    if (request.method != "GET") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    try {
      return support_.build_json_response(
          200,
          naim::controller::TelemetryLiveStore::Instance().BuildSnapshot(
              support_.find_query_string(request, "plane"),
              support_.find_query_int(request, "history_seconds").value_or(0)),
          {});
    } catch (const std::exception& error) {
      return support_.build_json_response(
          500,
          json{{"status", "internal_error"},
               {"message", error.what()},
               {"path", request.path}},
          {});
    }
  }

  if (request.path == "/api/v1/telemetry/health") {
    if (request.method != "GET") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    try {
      return support_.build_json_response(
          200,
          naim::controller::TelemetryLiveStore::Instance().BuildHealth(
              support_.find_query_string(request, "plane")),
          {});
    } catch (const std::exception& error) {
      return support_.build_json_response(
          500,
          json{{"status", "internal_error"},
               {"message", error.what()},
               {"path", request.path}},
          {});
    }
  }

  if (request.path == "/api/v1/telemetry/metrics") {
    if (request.method != "GET") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    try {
      HttpResponse response;
      response.status_code = 200;
      response.content_type = "text/plain; version=0.0.4; charset=utf-8";
      response.body =
          naim::controller::TelemetryLiveStore::Instance().BuildOpenMetrics(
              support_.find_query_string(request, "plane"));
      return response;
    } catch (const std::exception& error) {
      return support_.build_json_response(
          500,
          json{{"status", "internal_error"},
               {"message", error.what()},
               {"path", request.path}},
          {});
    }
  }

  if (request.path == "/api/v1/host-health") {
    if (request.method != "GET") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    try {
      if (support_.read_model_service() == nullptr) {
        throw std::runtime_error("read model service is not configured");
      }
      return support_.build_json_response(
          200,
          support_.read_model_service()->BuildHostHealthPayload(
              db_path,
              support_.find_query_string(request, "node"),
              support_.find_query_int(request, "stale_after")
                  .value_or(support_.default_stale_after_seconds())),
          {});
    } catch (const std::exception& error) {
      return support_.build_json_response(
          500,
          json{{"status", "internal_error"},
               {"message", error.what()},
               {"path", request.path}},
          {});
    }
  }

  if (request.path == "/api/v1/disk-state") {
    if (request.method != "GET") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    try {
      if (support_.read_model_service() == nullptr) {
        throw std::runtime_error("read model service is not configured");
      }
      return support_.build_json_response(
          200,
          support_.read_model_service()->BuildDiskStatePayload(
              db_path,
              support_.find_query_string(request, "node"),
              support_.find_query_string(request, "plane")),
          {});
    } catch (const std::exception& error) {
      return support_.build_json_response(
          500,
          json{{"status", "internal_error"},
               {"message", error.what()},
               {"path", request.path}},
          {});
    }
  }

  if (request.path == "/api/v1/rollout-actions") {
    if (request.method != "GET") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    try {
      if (support_.scheduler_view_service() == nullptr) {
        throw std::runtime_error("scheduler view service is not configured");
      }
      return support_.build_json_response(
          200,
          support_.scheduler_view_service()->BuildRolloutActionsPayload(
              support_.load_rollout_actions_view_data(
                  db_path,
                  support_.find_query_string(request, "node"),
                  support_.find_query_string(request, "plane"))),
          {});
    } catch (const std::exception& error) {
      return support_.build_json_response(
          500,
          json{{"status", "internal_error"},
               {"message", error.what()},
               {"path", request.path}},
          {});
    }
  }

  if (request.path == "/api/v1/rebalance-plan") {
    if (request.method != "GET") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    try {
      if (support_.scheduler_view_service() == nullptr) {
        throw std::runtime_error("scheduler view service is not configured");
      }
      return support_.build_json_response(
          200,
          support_.scheduler_view_service()->BuildRebalancePlanPayload(
              support_.load_rebalance_plan_view_data(
                  db_path,
                  support_.find_query_string(request, "node"),
                  support_.find_query_int(request, "stale_after")
                      .value_or(support_.default_stale_after_seconds()),
                  support_.find_query_string(request, "plane"))),
          {});
    } catch (const std::exception& error) {
      return support_.build_json_response(
          500,
          json{{"status", "internal_error"},
               {"message", error.what()},
               {"path", request.path}},
          {});
    }
  }

  if (request.path == "/api/v1/events") {
    if (request.method != "GET") {
      return support_.build_json_response(
          405, json{{"status", "method_not_allowed"}}, {});
    }
    try {
      if (support_.read_model_service() == nullptr) {
        throw std::runtime_error("read model service is not configured");
      }
      return support_.build_json_response(
          200,
          support_.read_model_service()->BuildEventsPayload(
              db_path,
              support_.find_query_string(request, "plane"),
              support_.find_query_string(request, "node"),
              support_.find_query_string(request, "worker"),
              support_.find_query_string(request, "category"),
              support_.find_query_int(request, "limit").value_or(100)),
          {});
    } catch (const std::exception& error) {
      return support_.build_json_response(
          500,
          json{{"status", "internal_error"},
               {"message", error.what()},
               {"path", request.path}},
          {});
    }
  }

  return std::nullopt;
}
