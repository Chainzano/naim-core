#pragma once

#include <optional>
#include <string>

#include "naim/api/auth/auth_http_support.h"
#include "naim/api/http/routed_request.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// Administration of controller users under /api/v1/auth/users. An administrator
// changes them in a browser session. An administrator can read them also in a
// session of naim-cli. Access keys and MCP requests cannot use these routes.
class UserAdminHttpService {
public:
  explicit UserAdminHttpService(const AuthHttpSupport &support);

  std::optional<HttpResponse> HandleRequest(const std::string &db_path,
                                            const naim::controller::RoutedRequest &routed) const;

private:
  enum class Resource { kUsers, kUser, kSessions, kPasskeys, kRecovery };

  static bool AcceptsSession(Resource resource, const HttpRequest &request,
                             const naim::AuthSessionRecord &session);

  const AuthHttpSupport &support_;
};

}  // namespace naim::controller
