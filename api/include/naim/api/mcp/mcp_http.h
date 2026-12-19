#pragma once
#include "naim/api/http/routed_request.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/http/controller_http_transport.h"
#include <functional>
#include <optional>
#include <string>
namespace naim::controller {
using McpDispatch = std::function<HttpResponse(const HttpRequest &)>;
std::optional<HttpResponse> HandleMcpRequest(const std::string &database,
                                             AuthSupportService &auth,
                                             const RoutedRequest &request,
                                             const McpDispatch &dispatch);
} // namespace naim::controller
