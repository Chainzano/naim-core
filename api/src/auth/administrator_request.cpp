#include "naim/api/auth/administrator_request.h"

namespace naim::controller {

AdministratorRequest::AdministratorRequest(const AuthHttpSupport& support,
                                           naim::ControllerStore& store,
                                           const HttpRequest& request,
                                           bool has_method,
                                           Session allowed) {
  const bool browser = allowed == Session::kBrowser;
  const auto session = support.authenticate_controller_user_session(store, request);
  if (!session) {
    refusal_ = Refuse(support, 401, "unauthorized", "authentication required");
  } else if (session->first.role != "admin" || !session->second.IsPersonal() ||
             (browser && session->second.session_kind != "web")) {
    refusal_ = Refuse(support, 403, "forbidden",
                      browser ? "administrator browser session required"
                              : "administrator session required");
  } else if (!has_method) {
    refusal_ = Refuse(support, 405, "method_not_allowed", "the route does not have this method");
  } else if (!support.IsSameOriginRequest(request)) {
    refusal_ = Refuse(support, 403, "same_origin_json_required",
                      "send JSON from the controller origin");
  } else {
    actor_ = {session->first.id, support.ResolveRequestRemoteAddress(request)};
  }
}

HttpResponse AdministratorRequest::Refuse(const AuthHttpSupport& support, int status,
                                          const std::string& code, const std::string& message) {
  return support.build_json_response(status, {{"status", code}, {"message", message}},
                                     {{"Cache-Control", "no-store"}});
}

}  // namespace naim::controller
