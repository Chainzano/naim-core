#pragma once

#include <map>
#include <optional>
#include <string>

#include "http/controller_http_transport.h"
#include "http/controller_http_types.h"

namespace naim::controller {

// Sends operator and application requests of /api/v1/planes/<plane>/office
// to the office service of the plane. The caller has authenticated the plane
// request. The office service accepts only the plane runtime token: the
// controller adds it, or hostd adds it on the node of the office.
class PlaneOfficeService final {
 public:
  HttpResponse Proxy(const std::string& db_path,
                     const std::string& plane_name,
                     const HttpRequest& request,
                     const std::string& path_suffix) const;

  // The office path for `path_suffix` (the part after /office) with the query
  // parameters that the office reads, or nullopt for an invalid request.
  // Without `allow_wait` the path has no wait_ms: hostd runs proxy requests
  // one at a time, so a held event request would stop the other work of the
  // node.
  static std::optional<std::string> BuildUpstreamPath(
      const std::string& path_suffix,
      const std::map<std::string, std::string>& query,
      bool allow_wait = true);

  // The error code of a failed answer. The office answers
  // {"error": "<code>"}; the proxy answers {"error": {"code": "<code>"}}.
  static std::string ErrorCode(const HttpResponse& response);
};

}  // namespace naim::controller
