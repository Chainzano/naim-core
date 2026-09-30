#pragma once

#include <optional>
#include <string>

namespace naim {

// The token is read through the child's standard input. It never enters argv.
std::string StoreHuggingFaceToken(const std::string &token);
std::optional<std::string> ReadHuggingFaceToken();
std::optional<std::string> ReadHuggingFaceUsername();

} // namespace naim
