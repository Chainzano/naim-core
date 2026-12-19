#include "naim/api/mcp/mcp_reply.h"

#include <stdexcept>

#include "naim/http/http_message_support.h"

namespace naim::controller {

HttpResponse McpReply::Of(const int status, const nlohmann::json& body) {
  return HttpMessageSupport::BuildJsonResponse(
      status, body, {{"Cache-Control", "no-store"}, {"X-Content-Type-Options", "nosniff"}});
}

HttpResponse McpReply::OfCurrentException() {
  try {
    throw;
  } catch (const std::out_of_range& error) {
    return Of(404, {{"code", "not_found"}, {"message", error.what()}});
  } catch (const nlohmann::json::exception&) {
    return Of(422, {{"code", "invalid_input"},
                    {"message",
                     "Complete the fields from naim_describe or reload the key settings."}});
  } catch (const std::invalid_argument& error) {
    return Of(422, {{"code", "invalid_input"}, {"message", error.what()}});
  } catch (const std::exception&) {
    return Of(503, {{"code", "mcp_operation_unavailable"},
                    {"message",
                     "The module is unavailable or the request does not match its schema. Read its "
                     "current state before retrying."}});
  }
}

}  // namespace naim::controller
