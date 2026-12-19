#pragma once

#include <optional>
#include <string>

#include "naim/api/http/routed_request.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// The HTTP routes of the Training storage nodes
// (/api/v1/training/storage/policy/<node> and /api/v1/training/storage/browse).
// It calls TrainingStorageService.
class TrainingStorageHttpService final {
 public:
  std::optional<HttpResponse> TryHandle(const std::string& db_path,
                                        const RoutedRequest& request) const;

 private:
  static HttpResponse HandlePolicy(const std::string& db_path, const RoutedRequest& routed);
  static HttpResponse HandleBrowse(const std::string& db_path, const RoutedRequest& routed);
  static HttpResponse HandleListing(const std::string& db_path, const RoutedRequest& routed);
};

}  // namespace naim::controller
