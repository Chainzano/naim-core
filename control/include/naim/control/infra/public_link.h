#pragma once

#include <string>

namespace naim::controller {

// The address of a Web UI page: NAIM_PUBLIC_URL and the path in the variable
// `path_variable`, for example "/register/{}", with `value` in place of "{}".
// Empty when a variable is not set: this program knows no pages of the Web UI.
std::string PublicLink(const char* path_variable, const std::string& value);

}  // namespace naim::controller
