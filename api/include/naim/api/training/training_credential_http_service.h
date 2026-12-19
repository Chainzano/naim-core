#pragma once

#include <optional>
#include <string>

#include "naim/api/http/routed_request.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"
#include "naim/settings/hugging_face_settings.h"

namespace naim::controller {

// The HTTP routes of the Training credential profiles
// (/api/v1/training/credentials). It calls TrainingCredentialService.
class TrainingCredentialHttpService final {
 public:
  explicit TrainingCredentialHttpService(const HuggingFaceSettings& hugging_face)
      : hugging_face_(hugging_face) {}

  std::optional<HttpResponse> TryHandle(const std::string& db_path,
                                        const RoutedRequest& request) const;

 private:
  const HuggingFaceSettings& hugging_face_;
};

}  // namespace naim::controller
