#pragma once

#include <map>
#include <optional>
#include <string>

#include "naim/api/http/routed_request.h"
#include "naim/api/mcp/mcp_callers.h"
#include "naim/api/mcp/mcp_dispatch.h"
#include "naim/api/mcp/mcp_request_limit.h"
#include "naim/api/settings/control_node_settings.h"
#include "naim/http/controller_http_transport.h"

namespace naim::controller {

// The HTTP endpoint of MCP clients (Streamable HTTP): POST /mcp. Each request
// has its access key and gets one JSON answer, without a session or a stream.
class McpEndpoint final {
 public:
  McpEndpoint(std::string database, const ControlNodeSettings& settings);

  // nullopt: the request is for another route.
  std::optional<HttpResponse> TryHandle(const RoutedRequest& request,
                                        const McpDispatch& dispatch) const;

 private:
  // The refusal of a request with a wrong address, origin or form of the key.
  std::optional<HttpResponse> CheckCaller(const HttpRequest& request) const;
  // The refusal of a request with a wrong method, type or size.
  static std::optional<HttpResponse> CheckMessage(const HttpRequest& request);
  static bool AcceptsJson(const HttpRequest& request);
  HttpResponse Answer(const HttpRequest& request, const McpDispatch& dispatch) const;
  static HttpResponse Refuse(int status, const std::string& code,
                             const std::map<std::string, std::string>& headers = {});
  static HttpResponse RefuseKey(const std::string& code);
  static HttpResponse Reply(int status, const std::string& body,
                            std::map<std::string, std::string> headers = {});

  std::string database_;
  McpCallers callers_;
  mutable McpRequestLimit all_requests_;
  mutable McpRequestLimit key_requests_;
};

}  // namespace naim::controller
