#include "naim/control/training/training_controller_link_requests.h"

#include <stdexcept>

#include <nlohmann/json.hpp>

#include "naim/control/auth/auth_support_service.h"
#include "naim/control/infra/controller_composition_support.h"
#include "naim/control/training/training_controller_link.h"
#include "naim/control/training/training_request_credentials.h"
#include "naim/http/http_message_support.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {
namespace {
using Json = nlohmann::json;
constexpr auto Root = TrainingControllerLinkRequests::kRoot;
} // namespace

HttpResponse TrainingControllerLinkRequests::Reply(int status,
                                                   const Json &value) {
  return naim::controller::HttpMessageSupport::BuildJsonResponse(status, value, {});
}

std::optional<HttpResponse>
TrainingControllerLinkRequests::Handle(const std::string &database,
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
        AuthSupportService().AuthenticateControllerUserSession(store, TrainingRequestCredentials::From(request));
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
} // namespace naim::controller
