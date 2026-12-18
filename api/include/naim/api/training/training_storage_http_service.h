#pragma once

#include <optional>
#include <string>

#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// The HTTP routes of the Training storage nodes
// (/api/v1/training/storage/policy/<node> and /api/v1/training/storage/browse).
// It calls TrainingStorageService.
class TrainingStorageHttpService final {
 public:
  std::optional<HttpResponse> TryHandle(const std::string& db_path,
                                        const HttpRequest& request) const;

 private:
  static HttpResponse HandlePolicy(const std::string& db_path, const HttpRequest& request);
  static HttpResponse HandleBrowse(const std::string& db_path, const HttpRequest& request);
};

}  // namespace naim::controller
