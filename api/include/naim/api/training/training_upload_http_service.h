#pragma once

#include <optional>
#include <string>

#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// The HTTP routes of the Training uploads (/api/v1/training/uploads). It calls
// TrainingUploadService.
class TrainingUploadHttpService final {
 public:
  std::optional<HttpResponse> TryHandle(const std::string& db_path,
                                        const HttpRequest& request) const;
};

}  // namespace naim::controller
