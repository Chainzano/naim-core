#include "naim/api/auth/administrator_request.h"

AdministratorRequest::AdministratorRequest(const AuthHttpSupport& support,
                                           naim::ControllerStore& store,
                                           const HttpRequest& request,
                                           bool has_method) {
  const auto session = support.authenticate_controller_user_session(store, request);
  if (!session) {
    refusal_ = Refuse(support, 401, "unauthorized", "authentication required");
  } else if (session->second.session_kind != "web" || session->first.role != "admin") {
    refusal_ = Refuse(support, 403, "forbidden", "administrator browser session required");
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
