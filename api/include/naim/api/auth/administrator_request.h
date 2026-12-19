#pragma once

#include <optional>
#include <string>

#include "naim/api/auth/auth_http_support.h"
#include "naim/control/auth/audit_actor.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// The check of a request that only an administrator can send who signed in, from
// the origin of the controller. An access key and an MCP key are refused.
// LoginLinkHttpService::RestrictLinkSession refuses a login link session
// before.
class AdministratorRequest final {
 public:
  enum class Session {
    // For a change of credentials.
    kBrowser,
    // Also a session of naim-cli.
    kPersonal,
  };

  // has_method: the route has the method of the request. If not, only an
  // administrator gets the answer 405.
  AdministratorRequest(const AuthHttpSupport& support,
                       naim::ControllerStore& store,
                       const HttpRequest& request,
                       bool has_method,
                       Session allowed);

  // The answer that refuses the request, or nothing.
  const std::optional<HttpResponse>& refusal() const { return refusal_; }
  // Only for a request that is not refused.
  const naim::controller::AuditActor& actor() const { return actor_; }

 private:
  static HttpResponse Refuse(const AuthHttpSupport& support, int status, const std::string& code,
                             const std::string& message);

  std::optional<HttpResponse> refusal_;
  naim::controller::AuditActor actor_;
};

}  // namespace naim::controller
