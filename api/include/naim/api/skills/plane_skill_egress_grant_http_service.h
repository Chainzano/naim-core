#pragma once

#include <optional>
#include <string>

#include "naim/api/http/routed_request.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/control/settings/controller_node_names.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// GET and POST /api/v1/planes/<plane>/skills/<skill>/egress-grants and
// DELETE .../egress-grants/<grant id>. The owner of a grant is the
// controller principal that stored it (a user or a service account), taken
// from the plane credential of the request; no header or body field names
// it. Another principal does not see the grant and gets 403 on its revoke.
class PlaneSkillEgressGrantHttpService {
 public:
  explicit PlaneSkillEgressGrantHttpService(const ControllerNodeNames& nodes) : nodes_(nodes) {}

  std::optional<HttpResponse> TryHandle(const std::string& db_path,
                                        AuthSupportService& auth,
                                        const RoutedRequest& request) const;

 private:
  enum class Action { kList, kAdd, kRevoke };

  const ControllerNodeNames& nodes_;
};

}  // namespace naim::controller
