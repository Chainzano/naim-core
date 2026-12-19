#pragma once

#include <optional>

#include "naim/api/http/routed_request.h"
#include "naim/http/controller_http_transport.h"

namespace naim::controller {

// The check of the server for the body of each request, before a handler reads
// it and before the sign-in.
class JsonBodyCheck final {
 public:
  // The refusal of a body above JsonDepth::kMaxLevels, or nullopt.
  static std::optional<HttpResponse> Refuse(const RoutedRequest& request);
};

}  // namespace naim::controller
