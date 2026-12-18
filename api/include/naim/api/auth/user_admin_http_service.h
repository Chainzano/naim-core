#pragma once

#include <optional>
#include <string>

#include "naim/api/auth/auth_http_support.h"
#include "naim/http/controller_http_types.h"

// Administration of controller users under /api/v1/auth/users. Only an
// administrator with a browser session can use it. Access keys and MCP
// requests cannot change users.
class UserAdminHttpService {
public:
  explicit UserAdminHttpService(const AuthHttpSupport &support);

  std::optional<HttpResponse> HandleRequest(const std::string &db_path,
                                            const HttpRequest &request) const;

private:
  const AuthHttpSupport &support_;
};
