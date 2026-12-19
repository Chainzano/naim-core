#pragma once

#include <functional>

#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// Runs a request of an MCP operation in the API of this controller.
using McpDispatch = std::function<HttpResponse(const HttpRequest&)>;

}  // namespace naim::controller
