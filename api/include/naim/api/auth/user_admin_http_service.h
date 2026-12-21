#pragma once

#include <optional>
#include <string>

#include "naim/api/auth/auth_http_support.h"
#include "naim/api/http/routed_request.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// Only administrators with a personal session can manage controller users.
class UserAdminHttpService {
public:
  explicit UserAdminHttpService(const AuthHttpSupport &support);

  std::optional<HttpResponse> HandleRequest(const std::string &db_path,
                                            const naim::controller::RoutedRequest &routed) const;

private:
  enum class Resource { kUsers, kUser, kSessions, kPasskeys, kRecovery };

  const AuthHttpSupport &support_;
};

}  // namespace naim::controller
