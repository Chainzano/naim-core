#include "naim/api/campus/campus_http_service.h"

#include <chrono>
#include <exception>

#include "naim/api/http/route_actions.h"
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

HttpResponse CampusHttpService::ListInbox(const std::string& db_path,
                                          const ICampusOfficeClient&,
                                          const RoutedRequest& request) {
  const auto snapshot = CampusSnapshotBuilder{}.Build(db_path, kStaleAfterSeconds);
  const auto district = request.http().query_params.find("district");
  const auto shown = [&](const json& entry) {
    return district == request.http().query_params.end() ||
           entry.at("district") == district->second;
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

HttpResponse CampusHttpService::Approve(const std::string& db_path,
                                        const ICampusOfficeClient& offices,
                                        const RoutedRequest& request) {
  const auto snapshot = CampusSnapshotBuilder{}.Build(db_path, kStaleAfterSeconds);
  return Json(200, CampusInboxService(offices).Decide(Body(request.http()), snapshot.inbox));
}

HttpResponse CampusHttpService::Answer(const std::string&,
                                       const ICampusOfficeClient& offices,
                                       const RoutedRequest& request) {
  return Json(200, CampusInboxService(offices).Answer(Body(request.http())));
}

HttpResponse CampusHttpService::ListRollouts(const std::string& db_path,
                                             const ICampusOfficeClient& offices,
                                             const RoutedRequest&) {
  return Json(200, json{{"rollouts", CampusRolloutService(db_path, offices).List(20)}});
}

HttpResponse CampusHttpService::CreateRollout(const std::string& db_path,
                                              const ICampusOfficeClient& offices,
                                              const RoutedRequest& request) {
  return Json(201, CampusRolloutService(db_path, offices).Create(
                       Body(request.http()), OfficePlanes(db_path), NowMs()));
}

HttpResponse CampusHttpService::ControlRollout(const std::string& db_path,
                                               const ICampusOfficeClient& offices,
                                               const RoutedRequest& request) {
  return Json(200, CampusRolloutService(db_path, offices).Control(
                       request.Argument("id"), request.Argument("action"), NowMs()));
}

HttpResponse CampusHttpService::WrongMethod(const RoutedRequest& request) {
  std::string methods;
  for (const auto* route : request.path_routes()) {
    methods += (methods.empty() ? "" : " or ") + route->method;
  }
  return Error(405, "method_not_allowed", "use " + methods);
}

std::optional<HttpResponse> CampusHttpService::TryHandle(const std::string& db_path,
                                                         const std::string&,
                                                         const RoutedRequest& request) const {
  static const RouteActions<Action> actions{
      {"campus.inbox.list", &CampusHttpService::ListInbox},
      {"campus.inbox.approve", &CampusHttpService::Approve},
      {"campus.inbox.answer", &CampusHttpService::Answer},
      {"campus.rollouts.list", &CampusHttpService::ListRollouts},
      {"campus.rollouts.create", &CampusHttpService::CreateRollout},
      {"campus.rollouts.control", &CampusHttpService::ControlRollout},
  };
  const auto* action = actions.Find(request);
  if (action == nullptr) {
    return actions.HasPath(request) ? std::optional(WrongMethod(request)) : std::nullopt;
  }
  try {
    return (*action)(db_path, CampusPlaneOfficeClient(db_path, nodes_), request);
  } catch (const CampusRequestError& error) {
    return Error(error.status(), error.code(), error.what(), error.details());
  } catch (const std::exception& error) {
    return Error(500, "internal_error", error.what());
  }
}

}  // namespace naim::controller
