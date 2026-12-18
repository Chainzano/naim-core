#include "naim/control/training/training_request_credentials.h"

#include "naim/http/http_request_reader.h"

namespace naim::controller {

AuthCredentials TrainingRequestCredentials::From(const HttpRequest& request) {
  AuthCredentials credentials;
  credentials.method = request.method;
  credentials.path = request.path;
  credentials.session_header_token = HttpRequestReader::Header(request, "x-naim-session-token");
  credentials.session_cookie_token = HttpRequestReader::Cookie(request, "naim.sid");
  credentials.bearer_token = HttpRequestReader::BearerToken(request);
  credentials.plane_runtime_role =
      HttpRequestReader::Header(request, "x-naim-plane-runtime-role");
  credentials.plane_runtime_plane =
      HttpRequestReader::Header(request, "x-naim-plane-runtime-plane");
  credentials.plane_runtime_instance =
      HttpRequestReader::Header(request, "x-naim-plane-runtime-instance");
  credentials.plane_runtime_node =
      HttpRequestReader::Header(request, "x-naim-plane-runtime-node");
  credentials.mcp_identity = request.mcp_identity;
  return credentials;
}

}  // namespace naim::controller
