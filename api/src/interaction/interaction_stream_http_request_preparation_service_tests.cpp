#include <unistd.h>

#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

#include "naim/api/interaction/interaction_stream_http_request_preparation_service.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/control/interaction/interaction_conversation_service.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"

using naim::ControllerTransportError;
using naim::HttpRequest;
using naim::controller::AuthSupportService;

namespace {

void Expect(bool condition, const std::string &message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::string MakeTempDbPath(const std::string &stem) {
  const auto path = std::filesystem::temp_directory_path() /
                    (stem + "-" + std::to_string(::getpid()) + ".db");
  std::filesystem::remove(path);
  return path.string();
}

naim::controller::PlaneInteractionResolution
BuildReadyResolution(const std::string &plane_name) {
  naim::controller::PlaneInteractionResolution resolution;
  resolution.desired_state.plane_name = plane_name;
  resolution.status_payload = {
      {"plane_name", plane_name},
      {"interaction_enabled", true},
      {"ready", true},
      {"reason", "ready"},
      {"served_model_name", "demo-served"},
      {"active_model_id", "demo-model"},
  };
  resolution.target = naim::controller::ControllerEndpointTarget{
      "http://127.0.0.1:8080",
      "127.0.0.1",
      8080,
      "",
  };
  return resolution;
}

void TestPrepareBuildsSetupForAuthenticatedRequest() {
  const std::string db_path = MakeTempDbPath("interaction-stream-http-prepare");
  const naim::controller::InteractionStreamRequestResolver resolver(
      [](const std::string &, const std::string &plane_name) {
        return BuildReadyResolution(plane_name);
      },
      [](const naim::controller::PlaneInteractionResolution &,
         naim::controller::InteractionRequestContext *) {
        return std::optional<naim::controller::InteractionValidationError>{};
      });
  const naim::controller::InteractionStreamHttpRequestPreparationService
      service(resolver, [](const naim::controller::PlaneInteractionResolution &,
                           naim::controller::InteractionRequestContext *) {
        return std::optional<naim::controller::InteractionValidationError>{};
      });
  AuthSupportService auth_support;
  HttpRequest request;
  request.method = "POST";
  request.path =
      "/api/v1/planes/demo-plane/interaction/chat/completions/stream";
  request.body = R"({"messages":[{"role":"user","content":"hello"}]})";
  {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto user = store.CreateBootstrapAdmin("stream-user");
    request.headers["x-naim-session-token"] =
        auth_support.CreateControllerSession(store, user.id, "web");
  }

  const auto result = service.Prepare(
      db_path, naim::controller::RoutedRequest(request), "req-1", auth_support);
  Expect(!result.error_response.has_value(),
         "an authenticated request to a ready plane should not return an error");
  Expect(result.setup.has_value(),
         "an authenticated request to a ready plane should return setup");
  Expect(result.setup->plane_name == "demo-plane",
         "setup should preserve plane name");
  Expect(result.setup->request_context.request_id == "req-1",
         "setup should preserve request id");
  Expect(!result.setup->request_context.conversation_session_id.empty(),
         "setup should prepare conversation session id");
  Expect(result.setup->resolved_policy.mode == "default-fallback",
         "setup should resolve fallback completion policy");
  std::cout << "ok: interaction-stream-http-prepare-ready-plane" << '\n';

  std::filesystem::remove(db_path);
}

void TestPrepareRejectsRequestWithoutCredential() {
  const std::string db_path =
      MakeTempDbPath("interaction-stream-http-prepare-protected");
  const naim::controller::InteractionStreamRequestResolver resolver(
      [](const std::string &, const std::string &plane_name) {
        return BuildReadyResolution(plane_name);
      },
      [](const naim::controller::PlaneInteractionResolution &,
         naim::controller::InteractionRequestContext *) {
        return std::optional<naim::controller::InteractionValidationError>{};
      });
  const naim::controller::InteractionStreamHttpRequestPreparationService
      service(resolver, [](const naim::controller::PlaneInteractionResolution &,
                           naim::controller::InteractionRequestContext *) {
        return std::optional<naim::controller::InteractionValidationError>{};
      });
  AuthSupportService auth_support;
  HttpRequest request;
  request.method = "POST";
  request.path =
      "/api/v1/planes/protected-plane/interaction/chat/completions/stream";
  request.body = R"({"messages":[{"role":"user","content":"hello"}]})";

  const auto result = service.Prepare(
      db_path, naim::controller::RoutedRequest(request), "req-2", auth_support);
  Expect(result.error_response.has_value(),
         "a plane request without a credential should return an error");
  Expect(result.error_response->status_code == 401,
         "a plane request without a credential should return 401");
  const auto payload = nlohmann::json::parse(result.error_response->body);
  Expect(payload.at("error").at("code").get<std::string>() == "unauthorized",
         "the error should preserve the unauthorized code");
  std::cout << "ok: interaction-stream-http-prepare-requires-credential" << '\n';

  std::filesystem::remove(db_path);
}

void TestPrepareUsesExternalOwnerForSecuredConnectionSession() {
  const std::string db_path =
      MakeTempDbPath("interaction-stream-http-prepare-secured");
  naim::ControllerStore store(db_path);
  store.Initialize();
  naim::DesiredState plane;
  plane.plane_name = "protected-plane";
  plane.secured_connection = naim::SecuredConnectionFeatureSpec{true, {"scu-test"}};
  store.ReplaceDesiredState(plane, 1);
  store.UpsertSecuredConnectionUser({
      "scu-test",
      "terminal-a",
      "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAITestOnly test@example",
      "SHA256:test",
      "terminal-a SHA256:test",
      "",
      "2026-05-06 00:00:00",
      "2026-05-06 00:00:00",
      "",
  });
  store.InsertSecuredConnectionSession({
      naim::ComputeSha256Hex("secured-token-test"),
      "scu-test",
      "protected-plane",
      "2099-01-01 00:00:00",
      "2026-05-06 00:00:00",
      "",
      "",
  });

  const naim::controller::InteractionStreamRequestResolver resolver(
      [](const std::string &, const std::string &plane_name) {
        return BuildReadyResolution(plane_name);
      },
      [](const naim::controller::PlaneInteractionResolution &,
         naim::controller::InteractionRequestContext *) {
        return std::optional<naim::controller::InteractionValidationError>{};
      });
  const naim::controller::InteractionStreamHttpRequestPreparationService
      service(resolver, [](const naim::controller::PlaneInteractionResolution &,
                           naim::controller::InteractionRequestContext *) {
        return std::optional<naim::controller::InteractionValidationError>{};
      });
  AuthSupportService auth_support;
  HttpRequest request;
  request.method = "POST";
  request.path =
      "/api/v1/planes/protected-plane/interaction/chat/completions/stream";
  request.headers["x-naim-session-token"] = "secured-token-test";
  request.body = R"({"messages":[{"role":"user","content":"hello"}]})";

  const auto result = service.Prepare(
      db_path, naim::controller::RoutedRequest(request), "req-3", auth_support);
  Expect(!result.error_response.has_value(),
         "secured connection session should authorize protected plane request");
  Expect(result.setup.has_value(),
         "secured connection request should return setup");
  Expect(
      result.setup->request_context.owner_kind ==
          "secured_connection:7fff86ef51c3be788e2bafec",
      "secured connection conversation owner should not use users table ids");
  Expect(!result.setup->request_context.owner_user_id.has_value(),
         "secured connection conversation owner_user_id should remain null");
  Expect(result.setup->request_context.auth_session_kind == "secured_ssh",
         "secured connection auth session kind should be preserved");
  std::cout << "ok: interaction-stream-http-prepare-secured-owner" << '\n';

  std::filesystem::remove(db_path);
}

void TestServiceAccountUsesExternalStableOwner() {
  naim::UserRecord service_user;
  service_user.id = 0;
  service_user.username = "sentinel-runtime";
  service_user.role = "service";
  naim::AuthSessionRecord service_session;
  service_session.token_hash = "rotatable-token-hash";
  service_session.session_kind = "service";
  service_session.principal_id = "sa-sentinel-runtime";

  const auto principal =
      naim::controller::BuildInteractionConversationPrincipal(
          std::make_pair(service_user, service_session));
  Expect(principal.owner_kind == "service_account:sa-sentinel-runtime",
         "service account conversations should use the stable account id");
  Expect(!principal.owner_user_id.has_value(),
         "service account conversations must not reference users(id=0)");
  Expect(principal.auth_session_kind == "service",
         "service account auth kind should be preserved");
  std::cout << "ok: interaction-stream-http-prepare-service-owner" << '\n';
}

void TestTransportFailureIsRetryableAndMissingPlaneRemainsNotFound() {
  const auto check = [](bool transport) {
    const naim::controller::InteractionStreamRequestResolver resolver(
        [transport](const std::string &, const std::string &)
            -> naim::controller::PlaneInteractionResolution {
          if (transport)
            throw ControllerTransportError(
                "failed to connect to controller target");
          throw std::runtime_error("plane does not exist");
        },
        [](const naim::controller::PlaneInteractionResolution &,
           naim::controller::InteractionRequestContext *) {
          return std::optional<naim::controller::InteractionValidationError>{};
        });
    const auto result = resolver.Resolve(
        "unused.db", "demo",
        R"({"messages":[{"role":"user","content":"check"}]})",
        "transport-check");
    Expect(result.error_response.has_value(),
           "resolver failure must return a typed error");
    Expect(result.error_response->status_code == (transport ? 503 : 404),
           "transport failure must not look like a missing plane");
    const auto error = result.error_response->payload.at("error");
    Expect(error.at("code") == (transport ? "plane_transport_unavailable"
                                          : "plane_not_found") &&
               error.at("retryable").get<bool>() == transport,
           "retry policy must match the actual failure");
  };
  check(true);
  check(false);
}

} // namespace

int interaction_stream_http_request_preparation_service_tests() {
  TestTransportFailureIsRetryableAndMissingPlaneRemainsNotFound();
  TestPrepareBuildsSetupForAuthenticatedRequest();
  TestPrepareRejectsRequestWithoutCredential();
  TestPrepareUsesExternalOwnerForSecuredConnectionSession();
  TestServiceAccountUsesExternalStableOwner();
  return 0;
}
