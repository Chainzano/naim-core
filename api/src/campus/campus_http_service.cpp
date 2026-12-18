#include "naim/api/campus/campus_http_service.h"

#include <chrono>
#include <exception>

#include "naim/control/campus/campus_inbox_service.h"
#include "naim/control/campus/campus_plane_office_client.h"
#include "naim/control/campus/campus_request_error.h"
#include "naim/control/campus/campus_rollout_service.h"
#include "naim/control/campus/campus_snapshot_builder.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

using nlohmann::json;

HttpResponse CampusHttpService::Json(int status_code, const json& payload) {
  HttpResponse response;
  response.status_code = status_code;
  response.content_type = "application/json";
  response.headers["Content-Type"] = response.content_type;
  response.body = payload.dump();
  return response;
}

HttpResponse CampusHttpService::Error(int status_code, const std::string& code,
                                      const std::string& message, const json& details) {
  json payload{{"status", "error"},
               {"error", {{"code", code}, {"message", message}}},
               {"message", message}};
  if (!details.is_null()) payload["error"]["details"] = details;
  return Json(status_code, payload);
}

std::int64_t CampusHttpService::NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

json CampusHttpService::Body(const HttpRequest& request) {
  const auto body =
      request.body.empty() ? json::object() : json::parse(request.body, nullptr, false);
  if (!body.is_object()) {
    throw CampusRequestError(400, "invalid_json", "the request body must be a JSON object");
  }
  return body;
}

std::set<std::string> CampusHttpService::OfficePlanes(const std::string& db_path) {
  naim::ControllerStore store(db_path);
  store.Initialize();
  std::set<std::string> planes;
  for (const auto& state : store.LoadDesiredStates()) {
    for (const auto& instance : state.instances) {
      if (instance.role == naim::InstanceRole::Office) planes.insert(state.plane_name);
    }
  }
  return planes;
}

HttpResponse CampusHttpService::Inbox(const std::string& db_path,
                                      const ICampusOfficeClient& offices,
                                      const HttpRequest& request) {
  const auto suffix = request.path.substr(kInboxPath.size());
  if (suffix.empty()) {
    if (request.method != "GET") return Error(405, "method_not_allowed", "use GET");
    const auto snapshot = CampusSnapshotBuilder{}.Build(db_path, kStaleAfterSeconds);
    const auto district = request.query_params.find("district");
    const auto shown = [&](const json& entry) {
      return district == request.query_params.end() || entry.at("district") == district->second;
    };
    json items = json::array();
    json planes = json::array();
    for (const auto& item : snapshot.inbox) {
      if (shown(item)) items.push_back(item);
    }
    for (const auto& plane : snapshot.inbox_planes) {
      if (shown(plane)) planes.push_back(plane);
    }
    return Json(200,
                json{{"contract", "naim-campus-inbox/1"}, {"items", items}, {"planes", planes}});
  }
  if (request.method != "POST") return Error(405, "method_not_allowed", "use POST");
  const CampusInboxService inbox(offices);
  if (suffix == "/approvals") {
    const auto snapshot = CampusSnapshotBuilder{}.Build(db_path, kStaleAfterSeconds);
    return Json(200, inbox.Decide(Body(request), snapshot.inbox));
  }
  if (suffix == "/answers") {
    return Json(200, inbox.Answer(Body(request)));
  }
  return Error(404, "not_found", "unknown campus inbox path");
}

HttpResponse CampusHttpService::Rollouts(const std::string& db_path,
                                         const ICampusOfficeClient& offices,
                                         const HttpRequest& request) {
  const auto suffix = request.path.substr(kRolloutsPath.size());
  CampusRolloutService rollouts(db_path, offices);
  if (suffix.empty()) {
    if (request.method == "GET") return Json(200, json{{"rollouts", rollouts.List(20)}});
    if (request.method == "POST")
      return Json(201, rollouts.Create(Body(request), OfficePlanes(db_path), NowMs()));
    return Error(405, "method_not_allowed", "use GET or POST");
  }
  // /<id>/<action>
  const auto slash = suffix.find('/', 1);
  if (suffix.front() != '/' || slash == std::string::npos) {
    return Error(404, "not_found", "unknown campus rollout path");
  }
  if (request.method != "POST") return Error(405, "method_not_allowed", "use POST");
  return Json(200,
              rollouts.Control(suffix.substr(1, slash - 1), suffix.substr(slash + 1), NowMs()));
}

std::optional<HttpResponse> CampusHttpService::TryHandle(const std::string& db_path,
                                                         const std::string&,
                                                         const HttpRequest& request) const {
  const auto under = [&](std::string_view prefix) {
    return request.path.starts_with(prefix) &&
           (request.path.size() == prefix.size() || request.path[prefix.size()] == '/');
  };
  try {
    const CampusPlaneOfficeClient offices(db_path);
    if (under(kInboxPath)) return Inbox(db_path, offices, request);
    if (under(kRolloutsPath)) return Rollouts(db_path, offices, request);
  } catch (const CampusRequestError& error) {
    return Error(error.status(), error.code(), error.what(), error.details());
  } catch (const std::exception& error) {
    return Error(500, "internal_error", error.what());
  }
  return std::nullopt;
}

}  // namespace naim::controller
