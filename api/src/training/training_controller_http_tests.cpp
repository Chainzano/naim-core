#include "naim/api/training/training_controller_http.h"
#include "naim/api/training/training_controller_link_http_service.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/control/training/training_controller_link.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"
#include <filesystem>
#include <stdexcept>

using naim::HttpRequest;
using naim::controller::AuthSupportService;

int training_controller_http_tests() {
  using namespace naim::controller;
  using Json = nlohmann::json;
  const auto check = [](bool value, const char *message) {
    if (!value)
      throw std::runtime_error(message);
  };
  const auto root = std::filesystem::temp_directory_path() /
                    ("naim-controller-http-link-" +
                     naim::ComputeSha256Hex(naim::RandomTokenBase64(12)));
  std::filesystem::create_directories(root);
  const auto path = (root / "controller.sqlite").string();
  const auto remote_path = (root / "remote.sqlite").string();
  naim::ControllerStore store(path);
  store.Initialize();
  const auto admin = store.CreateBootstrapAdmin("administrator");
  AuthSupportService auth;
  HttpRequest request;
  request.path = "/api/v1/training/controller-links/identity";
  check(TrainingControllerLinkHttpService()
                .TryHandle(path, RoutedRequest(request))
                ->status_code == 401,
        "link identity accepted an unauthenticated browser");
  request.headers["x-naim-session-token"] =
      auth.CreateControllerSession(store, admin.id, "web");
  const auto identity_response =
      TrainingControllerLinkHttpService().TryHandle(path, RoutedRequest(request));
  check(identity_response->status_code == 200,
        "administrator could not get controller identity");
  const auto local_identity =
      Json::parse(identity_response->body).at("identity");
  const auto administrator_session = request.headers.at("x-naim-session-token");
  const auto invite = naim::RandomTokenBase64(24);
  store.CreateRegistrationInvite(admin.id, invite, "2100-01-01 00:00:00");
  const auto operator_user = store.CreateInvitedUser(invite, "operator");
  check(store.SetTrainingOperator(operator_user.id, true),
        "operator setup failed");
  request.headers["x-naim-session-token"] =
      auth.CreateControllerSession(store, operator_user.id, "web");
  check(TrainingControllerLinkHttpService()
                .TryHandle(path, RoutedRequest(request))
                ->status_code == 403,
        "a training operator could manage controller trust");
  request.headers["x-naim-session-token"] = administrator_session;
  TrainingControllerLink local(path), remote(remote_path);
  const auto remote_identity = remote.PublicIdentity();
  const auto approval = [](const Json &identity, bool receive) {
    return Json{{"identity", identity},
                {"name", "Approved test controller"},
                {"endpoint", "https://example.invalid/naim"},
                {"policy",
                 {{"send_checks", !receive},
                  {"receive_checks", receive},
                  {"max_gpu_ms", 60000},
                  {"max_gpus", 1},
                  {"nodes", Json::array({"gpu01"})},
                  {"runtimes",
                   Json::array({{{"action", "evaluate"},
                                 {"platform", "linux/arm64"},
                                 {"executor", "speech"},
                                 {"operation", "evaluate"},
                                 {"image", "example.invalid/runtime@sha256:" +
                                               std::string(64, 'a')}}})}}}};
  };
  request.method = "POST";
  request.path = "/api/v1/training/controller-links";
  request.body = "{";
  check(TrainingControllerLinkHttpService()
                .TryHandle(path, RoutedRequest(request))
                ->status_code == 422,
        "an invalid approval document did not return a field error");
  request.body = approval(remote_identity, true).dump();
  check(TrainingControllerLinkHttpService()
                .TryHandle(path, RoutedRequest(request))
                ->status_code == 201,
        "administrator could not approve peer");
  remote.Approve(approval(local_identity, false), "remote-admin");
  const std::string local_id = local_identity.at("fingerprint"),
                    remote_id = remote_identity.at("fingerprint");
  TrainingControllerExchangeRouteHandler exchange;
  HttpRequest packet;
  packet.method = "POST";
  packet.path = "/api/v1/training/controller-links/exchange";
  const auto sealed = remote.Seal(local_id, {{"action", "ping"}});
  packet.body = sealed.dump();
  const auto response = exchange.TryHandle(path, "", RoutedRequest(packet));
  check(response->status_code == 200, "approved encrypted HTTP ping failed");
  check(Json::parse(response->body).size() == 6,
        "API metadata changed the signed controller envelope");
  const auto opened =
      remote.Open(Json::parse(response->body), sealed.at("nonce"));
  check(opened.at("payload").at("ready") == true &&
            opened.at("payload").at("identity") == local_identity,
        "HTTP response lost its authenticated identity or nonce binding");
  check(exchange.TryHandle(path, "", RoutedRequest(packet))->status_code == 403,
        "HTTP exchange accepted a replay");
  packet.body = remote.Seal(local_id, {{"action", "capabilities"}}).dump();
  const auto capabilities = exchange.TryHandle(path, "", RoutedRequest(packet));
  check(capabilities->status_code == 200,
        "approved capabilities request failed");
  const auto capability_request = Json::parse(packet.body);
  const auto available = remote.Open(Json::parse(capabilities->body),
                                     capability_request.at("nonce"));
  check(available.at("payload").at("nodes").empty() &&
            available.at("payload").at("runtimes").empty(),
        "unregistered nodes or uninstalled runtimes were advertised");
  const auto refused_request =
      remote.Seal(local_id, {{"action", "checks.status"},
                             {"source_request_id", "missing-private-check"}});
  packet.body = refused_request.dump();
  const auto refusal = exchange.TryHandle(path, "", RoutedRequest(packet));
  check(refusal->status_code == 200 &&
            remote.Open(Json::parse(refusal->body), refused_request.at("nonce"))
                .at("payload")
                .contains("error"),
        "An authenticated domain refusal lost its signed response binding.");
  request.method = "PUT";
  request.body = "{}";
  check(TrainingControllerLinkHttpService()
                .TryHandle(path, RoutedRequest(request))
                ->status_code == 405,
        "unsupported root method did not return method error");
  request.method = "DELETE";
  request.path += "/" + remote_id;
  check(TrainingControllerLinkHttpService()
                .TryHandle(path, RoutedRequest(request))
                ->status_code == 200,
        "administrator could not revoke peer");
  packet.body = remote.Seal(local_id, {{"action", "ping"}}).dump();
  check(exchange.TryHandle(path, "", RoutedRequest(packet))->status_code == 403,
        "revoked peer retained HTTP exchange access");
  std::filesystem::remove_all(root);
  return 0;
}
