#include "training/training_controller_http.h"
#include "app/controller_composition_support.h"
#include "auth/auth_support_service.h"
#include "naim/state/sqlite_store.h"
#include "training/training_controller_checks.h"
#include "training/training_controller_link.h"
#include "training/training_executor_contract.h"

namespace naim::controller {
namespace {
using Json = nlohmann::json;
constexpr auto Root = "/api/v1/training/controller-links";
HttpResponse Reply(int status, const Json &value) {
  return composition_support::BuildJsonResponse(status, value, {});
}
Json Capabilities(const std::string &database, const Json &peer) {
  ControllerStore store(database);
  store.Initialize();
  Json nodes = Json::array(), runtimes = Json::array();
  if (!peer.at("policy").at("receive_checks").get<bool>())
    return {{"nodes", nodes}, {"runtimes", runtimes}};
  for (const auto &name : peer.at("policy").at("nodes")) {
    const auto host = store.LoadRegisteredHost(name.get<std::string>());
    if (host && host->registration_state == "registered") {
      const auto observation = store.LoadHostObservation(host->node_name);
      nodes.push_back(
          {{"node_name", host->node_name},
           {"session_state", host->session_state},
           {"gpu_telemetry",
            observation ? Json::parse(observation->gpu_telemetry_json.empty()
                                          ? "{}"
                                          : observation->gpu_telemetry_json)
                        : Json::object()}});
    }
  }
  for (const auto &allowed : peer.at("policy").at("runtimes")) {
    for (const auto &manifest : TrainingExecutors(store)) {
      if (manifest.at("id") != allowed.at("executor") ||
          manifest.at("image") != allowed.at("image"))
        continue;
      for (const auto &operation : manifest.at("operations"))
        if (operation.at("id") == allowed.at("operation"))
          runtimes.push_back({{"runtime", allowed},
                              {"operation", operation},
                              {"executor_version", manifest.at("version")},
                              {"executor", manifest}});
    }
  }
  return {{"nodes", nodes},
          {"runtimes", runtimes},
          {"max_gpu_ms", peer.at("policy").at("max_gpu_ms")},
          {"max_gpus", peer.at("policy").at("max_gpus")}};
}
} // namespace

std::optional<HttpResponse>
HandleTrainingControllerLinks(const std::string &database,
                              const HttpRequest &request) {
  if (request.path != Root &&
      !request.path.starts_with(std::string(Root) + "/"))
    return std::nullopt;
  if (request.path == std::string(Root) + "/exchange")
    return std::nullopt;
  try {
    ControllerStore store(database);
    store.Initialize();
    const auto user =
        AuthSupportService().AuthenticateControllerUserSession(store, request);
    if (!user)
      return Reply(
          401, {{"message",
                 "Sign in as an administrator to manage controller links."}});
    if (user->first.role != "admin")
      return Reply(
          403, {{"message",
                 "Administrator access is required for controller links."}});
    TrainingControllerLink link(database);
    if (request.method == "GET" && request.path == Root)
      return Reply(200, {{"peers", link.Peers()}});
    if (request.method == "GET" &&
        request.path == std::string(Root) + "/identity")
      return Reply(200, {{"identity", link.PublicIdentity()}});
    if (request.method == "POST" && request.path == Root) {
      if (request.body.size() > 65536)
        return Reply(413, {{"message",
                            "Use a controller approval smaller than 64 KiB."}});
      return Reply(201, {{"peer", link.Approve(Json::parse(request.body),
                                               user->first.username)}});
    }
    const auto suffix = request.path == Root
                            ? std::string{}
                            : request.path.substr(std::string(Root).size() + 1);
    if (request.method == "DELETE" && suffix.size() == 64) {
      link.Revoke(suffix, user->first.username);
      return Reply(200, {{"revoked", true}});
    }
    if (request.method == "POST" && suffix.ends_with("/check") &&
        suffix.size() == 70) {
      const auto fingerprint = suffix.substr(0, 64);
      const auto available =
          link.Exchange(fingerprint, {{"action", "capabilities"}})
              .at("payload");
      if (available.contains("error"))
        return Reply(409, {{"message", available.at("error")}});
      store.UpsertControllerSetting(
          "training.controller-capabilities." + fingerprint, available.dump());
      return Reply(200, {{"connection", available}});
    }
    return Reply(405, {{"message", "Use the controller link list, identity, "
                                   "approval, check or revoke action."}});
  } catch (const Json::exception &) {
    return Reply(422,
                 {{"message",
                   "The controller approval has invalid or missing fields."}});
  } catch (const std::invalid_argument &error) {
    return Reply(422, {{"message", error.what()}});
  } catch (const std::exception &) {
    return Reply(503, {{"message", "The controller link is unavailable. Check "
                                   "its address, trust and connection."}});
  }
}

std::optional<HttpResponse> TrainingControllerExchangeRouteHandler::TryHandle(
    const std::string &database, const std::string &artifacts,
    const HttpRequest &request) const {
  if (request.path != std::string(Root) + "/exchange")
    return std::nullopt;
  if (request.method != "POST")
    return Reply(405,
                 {{"message", "Use POST for a signed controller exchange."}});
  if (request.body.size() > 6 * 1024 * 1024)
    return Reply(413,
                 {{"message", "The sealed controller message is too large."}});
  try {
    TrainingControllerLink link(database);
    const auto envelope = Json::parse(request.body);
    const auto opened = link.Open(envelope);
    const auto action = opened.at("payload").value("action", std::string{});
    Json response;
    try {
      if (action == "ping")
        response = {{"ready", true}, {"identity", link.PublicIdentity()}};
      else if (action == "capabilities")
        response = Capabilities(database, opened.at("peer"));
      else if (action.starts_with("checks."))
        response = TrainingControllerChecks(database, artifacts)
                       .Receive(opened.at("peer"), opened.at("payload"));
      else
        response = {
            {"error", "This controller exchange action is not supported."}};
    } catch (const std::exception &error) {
      // An authenticated domain refusal remains signed and bound to the nonce.
      response = {{"error", error.what()}};
    }
    // Protocol fields are signed. API metadata must not change the envelope.
    return HttpResponse{
        200,
        "application/json",
        link.Seal(envelope.at("from"), response, opened.at("nonce")).dump(),
        {{"Cache-Control", "no-store"}}};
  } catch (const std::exception &) {
    return Reply(403, {{"message", "A current signed message from an approved "
                                   "controller is required."}});
  }
}
} // namespace naim::controller
