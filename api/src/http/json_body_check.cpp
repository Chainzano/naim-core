#include "naim/api/http/json_body_check.h"

#include <string>

#include "naim/api/http/route_list.h"
#include "naim/api/mcp/mcp_protocol.h"
#include "naim/http/http_message_support.h"
#include "naim/text/json_depth.h"

namespace naim::controller {

std::optional<HttpResponse> JsonBodyCheck::Refuse(const RoutedRequest& request) {
  if (!JsonDepth::IsTooDeep(request.http().body)) {
    return std::nullopt;
  }
  static const RouteList<bool> mcp{{"mcp-transport.endpoint", true}};
  if (mcp.HasPath(request)) {
    const auto answer = McpProtocol::DepthError();
    return HttpResponse{.status_code = answer.status,
                        .content_type = "application/json",
                        .body = answer.body->dump(),
                        .headers = {{"Cache-Control", "no-store"}}};
  }
  return HttpMessageSupport::BuildJsonResponse(
      400, {{"status", "json_too_deep"},
            {"message", "The request body has more than " +
                            std::to_string(JsonDepth::kMaxLevels) +
                            " levels of objects and arrays."}});
}

}  // namespace naim::controller
