#pragma once

#include <string>

#include "naim/api/http/routed_request.h"
#include "naim/control/settings/controller_node_names.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// The HTTP side of /api/v1/planes/<plane>/office: reads the values of a
// request that go to the office and makes the HTTP response. The caller has
// authenticated the plane request.
class PlaneOfficeHttpService final {
 public:
  // `path_suffix`: the part of the path after /office. `decided_by`: the
  // checked principal of an approval decision.
  static HttpResponse Handle(const std::string& db_path, const ControllerNodeNames& nodes,
                             const std::string& plane_name, const HttpRequest& request,
                             const std::string& path_suffix,
                             const std::string& decided_by = std::string());

  // The part of the path after /office.
  static std::string PathSuffix(const RoutedRequest& request);
};

}  // namespace naim::controller
