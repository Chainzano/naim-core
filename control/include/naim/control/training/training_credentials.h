#pragma once
#include "naim/settings/hugging_face_settings.h"
#include "naim/state/sqlite_store.h"
#include <nlohmann/json.hpp>

namespace naim::controller {
nlohmann::json TrainingCredentialProfiles(ControllerStore &store);
nlohmann::json SaveTrainingCredentialProfile(ControllerStore &store,
                                             const nlohmann::json &input,
                                             const HuggingFaceSettings &hugging_face);
nlohmann::json ResolveTrainingCredential(ControllerStore &store,
                                         const std::string &node,
                                         const nlohmann::json &operation,
                                         const nlohmann::json &parameters);
} // namespace naim::controller
