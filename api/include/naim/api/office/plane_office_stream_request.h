#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "naim/api/http/routed_request.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// Reads the request of GET /api/v1/planes/<plane>/office/stream. The stream
// itself is PlaneOfficeStream in Naim::Control.
class PlaneOfficeStreamRequest final {
 public:
  // The plane of a GET request for an office stream, or nothing.
  static std::optional<std::string> PlaneName(const RoutedRequest& request);
  // The last sequence number that the client has, 0 for a new client, or
  // nothing when the value is not a number. When both are set, the "after"
  // query parameter has priority over the Last-Event-ID header.
  static std::optional<std::int64_t> StartAfter(const HttpRequest& request);

 private:
  static bool IsIdentifier(const std::string& value);
};

}  // namespace naim::controller
