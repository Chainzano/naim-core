#pragma once

#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "naim/control/auth/auth_credentials.h"
#include "naim/control/infra/service_result.h"
#include "naim/settings/hugging_face_settings.h"

namespace naim::controller {

// The Training credential profiles. A caller that has the Training change right
// may list the profiles; only an administrator may save one.
class TrainingCredentialService final {
 public:
  static constexpr std::string_view kList = "training.credentials.list";
  static constexpr std::string_view kSave = "training.credentials.save";

  TrainingCredentialService(std::string db_path, const HuggingFaceSettings& hugging_face);

  // training.credentials.list
  ServiceResult List(const AuthCredentials& caller) const;
  // training.credentials.save: the body field id must be equal to profile_id.
  ServiceResult Save(const AuthCredentials& caller,
                     const std::string& profile_id,
                     const nlohmann::json& body) const;

 private:
  std::string db_path_;
  const HuggingFaceSettings& hugging_face_;
};

}  // namespace naim::controller
