#include "naim/api/delegation/controller_api_client.h"

#include <utility>

#include "naim/http/controller_request_context.h"

namespace naim::controller {

void ControllerApiClient::SetHandler(Handler handler) { handler_ = std::move(handler); }

bool ControllerApiClient::IsReady() const { return static_cast<bool>(handler_); }

HttpResponse ControllerApiClient::Send(const Request& request) const {
  HttpRequest http;
  http.method = request.method;
  http.path = request.path;
  http.body = request.body;
  http.mcp_identity = McpRequestIdentity{request.user_id, request.key_id, false};
  http.headers["content-type"] = "application/json";
  const ControllerRequestContext::Scope scope(http);
  return handler_(http);
}

}  // namespace naim::controller
