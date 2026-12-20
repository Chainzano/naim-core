#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/api/auth/auth_http_support.h"
#include "naim/api/http/routed_request.h"
#include "naim/control/auth/audit_actor.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// The service tokens of a plane, the conversations of a service account and the
// training operators. Only an administrator who signed in with a browser or
// with naim-cli can use these routes. An access key, an MCP key and a login link
// session cannot.
class CredentialAdminHttpService final {
 public:
  explicit CredentialAdminHttpService(const AuthHttpSupport& support);

  std::optional<HttpResponse> HandleRequest(const std::string& db_path,
                                            const naim::controller::RoutedRequest& routed) const;

 private:
  using Action = HttpResponse (CredentialAdminHttpService::*)(
      naim::ControllerStore& store,
      const naim::controller::RoutedRequest& routed,
      const naim::controller::AuditActor& actor) const;

  HttpResponse IssueServiceToken(naim::ControllerStore& store,
                                 const naim::controller::RoutedRequest& routed,
                                 const naim::controller::AuditActor& actor) const;
  HttpResponse RevokeServiceToken(naim::ControllerStore& store,
                                  const naim::controller::RoutedRequest& routed,
                                  const naim::controller::AuditActor& actor) const;
  HttpResponse ShowConversations(naim::ControllerStore& store,
                                 const naim::controller::RoutedRequest& routed,
                                 const naim::controller::AuditActor& actor) const;
  HttpResponse DeleteConversations(naim::ControllerStore& store,
                                   const naim::controller::RoutedRequest& routed,
                                   const naim::controller::AuditActor& actor) const;
  HttpResponse GrantTrainingOperator(naim::ControllerStore& store,
                                     const naim::controller::RoutedRequest& routed,
                                     const naim::controller::AuditActor& actor) const;
  HttpResponse RevokeTrainingOperator(naim::ControllerStore& store,
                                      const naim::controller::RoutedRequest& routed,
                                      const naim::controller::AuditActor& actor) const;

  HttpResponse SetTrainingOperator(naim::ControllerStore& store,
                                   const naim::controller::RoutedRequest& routed,
                                   const naim::controller::AuditActor& actor, bool enabled) const;
  // The answer for a wrong service name or an unknown plane.
  std::optional<HttpResponse> RefuseServiceToken(
      const naim::ControllerStore& store, const naim::controller::RoutedRequest& routed) const;
  // The answer for an unknown plane or service account.
  std::optional<HttpResponse> RefuseConversations(
      const naim::ControllerStore& store, const naim::controller::RoutedRequest& routed) const;
  HttpResponse Refuse(int status, const std::string& code, const std::string& message) const;
  // No answer of these routes may stay in a cache.
  HttpResponse Respond(int status, const nlohmann::json& payload) const;

  const AuthHttpSupport& support_;
};

}  // namespace naim::controller
