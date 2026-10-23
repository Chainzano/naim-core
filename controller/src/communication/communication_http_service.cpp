#include "communication/communication_http_service.h"
#include "app/controller_composition_support.h"
#include "telemetry/telemetry_live_store.h"
#include <app/controller_connector_service.h>

#include <cctype>
#include <nlohmann/json.hpp>
#include <string_view>

namespace naim::controller {

CommunicationHttpService::CommunicationHttpService(CommunicationHttpSupport support,
                                                   ControllerConnectorService& conenctor):
  support_(support), connector_service_(conenctor)
{

}

std::optional<HttpResponse>
CommunicationHttpService::HandleRequest(const std::string &db_path,
                                        const HttpRequest &request) const {

  // Create delegation needs artifacts_root, which the route handler receives
  // but HandleRequest doesn't — CommunicationServiceHandler forwards it via
  // TryHandle, so delegate to the create path first (it returns nullopt for
  // the legacy local-only flow).
  // NOTE: artifacts_root here is unavailable; the real create interception
  // lives in TryProxyPlaneCreateRequest called from the route handler.
  // Quiet delegation trigger first: an overloaded POST /start becomes a
  // delegated start (meta + start_plan + wait), UI sees a long local start.
  if (auto lifecycle = TryProxyPlaneLifecycleRequest(request)) {
    return lifecycle;
  }
  if (auto proxied = TryProxyDelegatedPlaneRequest(request)) {
    return proxied;
  }

  // allow execute reauest localy.
  return std::nullopt;

}

std::optional<std::string> CommunicationHttpService::PlaneNameFromPath(
    const std::string &path) {
  constexpr std::string_view kPrefix = "/api/v1/planes/";
  if (path.rfind(std::string(kPrefix), 0) != 0) {
    // Global (non-plane) endpoints: the pair-proxy envelope still carries
    // plane_name, resolved by the caller-provided header instead of the URL.
    return std::nullopt;
  }
  const std::string remainder = path.substr(kPrefix.size());
  const auto slash = remainder.find('/');
  if (slash == std::string::npos || slash == 0) {
    return std::nullopt;
  }
  return remainder.substr(0, slash);
}

std::optional<HttpResponse> CommunicationHttpService::TryProxyDelegatedPlaneRequest(
    const HttpRequest &request) const {
  // Pair-proxy traffic itself must never be re-proxied (loop guard).
  for (const auto &[key, value] : request.headers) {
    std::string lowered;
    lowered.reserve(key.size());
    for (unsigned char ch : key) {
      lowered.push_back(static_cast<char>(std::tolower(ch)));
    }
    if (lowered == "x-naim-pair-proxy" && value == "1") {
      return std::nullopt;
    }
  }
  // SSE streams are relayed at the socket layer (see ProxyStreamToSocket);
  // the JSON channel handles the rest.
  if (request.method == "POST" &&
      request.path.size() >= 34 &&
      request.path.compare(request.path.size() - 34, 34,
                           "/interaction/chat/completions/stream") == 0) {
    return std::nullopt;
  }
  std::optional<std::string> plane_name = PlaneNameFromPath(request.path);
  if (!plane_name.has_value()) {
    // Global endpoints: honor an explicit plane hint header so pair-proxy
    // callers can still address a staged foreign plan without a plane URL.
    for (const auto &[key, value] : request.headers) {
      std::string lowered;
      lowered.reserve(key.size());
      for (unsigned char ch : key) {
        lowered.push_back(static_cast<char>(std::tolower(ch)));
      }
      if (lowered == "x-naim-plane" && !value.empty()) {
        plane_name = value;
        break;
      }
    }
  }
  if (!plane_name.has_value() || plane_name->empty()) {
    return std::nullopt;
  }
  if (!connector_service_.IsDelegatedPlane(*plane_name)) {
    return std::nullopt;
  }
  return connector_service_.ProxyInteractionJson(*plane_name, request.method, request.path,
                                                 request.body, request.headers,
                                                 request.query_params);
}

std::optional<std::string> CommunicationHttpService::PlaneNameFromCreateBody(
    const std::string& body) {
  const auto payload = nlohmann::json::parse(body, nullptr, false);
  if (payload.is_discarded() || !payload.is_object()) {
    return std::nullopt;
  }
  // Creation payload shapes: flat {plane_name,...}, {desired_state:{plane_name}},
  // or {desired_state_v2:{plane_name,...}}.
  if (const auto direct = payload.value("plane_name", ""); !direct.empty()) {
    return direct;
  }
  for (const char* key : {"desired_state", "desired_state_v2"}) {
    if (payload.contains(key) && payload.at(key).is_object()) {
      if (const auto nested = payload.at(key).value("plane_name", "");
          !nested.empty()) {
        return nested;
      }
    }
  }
  return std::nullopt;
}

std::optional<HttpResponse> CommunicationHttpService::TryProxyPlaneCreateRequest(
    const std::string& db_path, const std::string& artifacts_root,
    const HttpRequest& request) const {
  // Pair-proxy traffic itself must never be re-proxied (loop guard).
  for (const auto &[key, value] : request.headers) {
    std::string lowered;
    lowered.reserve(key.size());
    for (unsigned char ch : key) {
      lowered.push_back(static_cast<char>(std::tolower(ch)));
    }
    if (lowered == "x-naim-pair-proxy" && value == "1") {
      return std::nullopt;
    }
  }
  // Only the collection endpoint: POST /api/v1/planes (exact match, no name).
  if (request.method != "POST" || request.path != "/api/v1/planes") {
    return std::nullopt;
  }
  // Quiet delegation trigger mirrors start: overload + ready pair.
  if (!connector_service_.isOverload()) {
    return std::nullopt;
  }
  if (connector_service_.status() != ControllerConnectorService::Ready) {

    // here we just wait Ready status. until is not ready we shoud process request as general request to create plan localy.
    // The Server connector know about our status and that we reqest a pair.
    return std::nullopt;
  }

  const auto plane_name = PlaneNameFromCreateBody(request.body);
  if (!plane_name.has_value() || plane_name->empty()) {
    return std::nullopt;
  }
  try {
    // Step 1: local upsert directly (no GPU/VRAM gate on this path — those
    // checks happen only at request handling / start time).
    const HttpResponse local = connector_service_.ExecuteLocalPlaneCreate(
        db_path, artifacts_root, request);
    if (local.status_code < 200 || local.status_code >= 300) {
      // Local validation failed (bad body, admission policy) — return it as-is,
      // never delegate an invalid plan.
      return local;
    }
    // Step 2: stage the meta on the pair node (create-only, no start_plan).
    const auto result = connector_service_.CreateDelegatedPlan(*plane_name);
    return build_json_response(result.http_code, result.payload, {});
  } catch (const std::exception &error) {
    // Never break the old UI: any pair failure falls back to nullopt so the
    // legacy local PlaneHttpService path handles the request as before.
    // NOTE: the local row already exists (step 1); the plan stays local-only.
    std::cerr << "delegated create proxy failed for plane '" << *plane_name
              << "': " << error.what() << std::endl;
    return std::nullopt;
  }
}

std::optional<HttpResponse> CommunicationHttpService::TryProxyPlaneLifecycleRequest(
    const HttpRequest &request) const {
  // Pair-proxy traffic itself must never be re-proxied (loop guard).
  for (const auto &[key, value] : request.headers) {
    std::string lowered;
    lowered.reserve(key.size());
    for (unsigned char ch : key) {
      lowered.push_back(static_cast<char>(std::tolower(ch)));
    }
    if (lowered == "x-naim-pair-proxy" && value == "1") {
      return std::nullopt;
    }
  }
  constexpr std::string_view kPrefix = "/api/v1/planes/";
  if (request.path.rfind(std::string(kPrefix), 0) != 0) {
    return std::nullopt;
  }
  const std::string remainder = request.path.substr(kPrefix.size());
  const auto slash = remainder.find('/');
  // POST /api/v1/planes/<name>/start|stop — remainder is "<name>/<op>".
  // DELETE /api/v1/planes/<name> — remainder is "<name>" (no slash).
  std::string plane_name;
  std::string op;
  if (slash == std::string::npos) {
    if (request.method != "DELETE") {
      return std::nullopt;
    }
    plane_name = remainder;
    op = "delete";
  } else {
    plane_name = remainder.substr(0, slash);
    const std::string tail = remainder.substr(slash);
    if (request.method == "POST" && tail == "/start") {
      op = "start";
    } else if (request.method == "POST" && tail == "/stop") {
      op = "stop";
    } else {
      return std::nullopt;
    }
  }
  if (plane_name.empty()) {
    return std::nullopt;
  }
  try {
    if (op == "start") {
      // Quiet delegation: overload + ready pair => delegate instead of a
      // local start. Already-delegated plans keep the legacy local path
      // (their interaction is proxied per-request by TryProxyDelegated...).
      if (connector_service_.IsDelegatedPlane(plane_name)) {
        return std::nullopt;
      }
      if (!connector_service_.isOverload()) {
        return std::nullopt;
      }
      if (connector_service_.status() != ControllerConnectorService::Ready) {
        return std::nullopt;
      }
      const auto result = connector_service_.StartDelegatedPlanStart(plane_name);
      return build_json_response(result.http_code, result.payload, {});
    }
    // stop/delete of a delegated-away plan go to the pair node; the local
    // row keeps its delegated_on mark (return path is out of scope).
    if (!connector_service_.IsDelegatedPlane(plane_name)) {
      return std::nullopt;
    }
    if (op == "stop") {
      const auto result = connector_service_.StopDelegatedPlane(plane_name);
      return build_json_response(result.http_code, result.payload, {});
    }
    const auto result = connector_service_.DeleteDelegatedPlane(plane_name);
    return build_json_response(result.http_code, result.payload, {});
  } catch (const std::exception &error) {
    // Never break the old UI: any pair failure falls back to nullopt so the
    // legacy local PlaneHttpService path handles the request as before.
    std::cerr << "delegated lifecycle proxy failed for plane '" << plane_name
              << "': " << error.what() << std::endl;
    return std::nullopt;
  }
}

HttpResponse
CommunicationHttpService::build_json_response(int status_code,
                                              const nlohmann::json &payload,
                                              const std::map<std::string, std::string> &headers) const {
  return naim::controller::composition_support::BuildJsonResponse(
    status_code,
    payload,
    headers);
}



}