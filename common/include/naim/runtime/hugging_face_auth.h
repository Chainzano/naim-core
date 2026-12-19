#pragma once

#include <optional>
#include <string>

#include "naim/settings/hugging_face_settings.h"

namespace naim {

// The token is read through the child's standard input. It never enters argv.
std::string StoreHuggingFaceToken(const HuggingFaceSettings &settings, const std::string &token);
std::optional<std::string> ReadHuggingFaceToken(const HuggingFaceSettings &settings);
std::optional<std::string> ReadHuggingFaceUsername(const HuggingFaceSettings &settings);

} // namespace naim
