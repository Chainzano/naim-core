#include "naim/client/config_folder.h"

#include <cstdlib>

namespace naim::client {

std::optional<std::filesystem::path> ConfigFolder::Find() {
#if defined(_WIN32)
  if (const auto* folder = _wgetenv(L"XDG_CONFIG_HOME"); folder != nullptr && *folder != L'\0') {
    return std::filesystem::path(folder) / "naim";
  }
  if (const auto* home = _wgetenv(L"HOME"); home != nullptr && *home != L'\0') {
    return std::filesystem::path(home) / ".config" / "naim";
  }
  if (const auto* appdata = _wgetenv(L"APPDATA"); appdata != nullptr && *appdata != L'\0') {
    return std::filesystem::path(appdata) / "naim";
  }
#else
  if (const char* folder = std::getenv("XDG_CONFIG_HOME"); folder != nullptr && *folder != '\0') {
    return std::filesystem::path(folder) / "naim";
  }
  if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
    return std::filesystem::path(home) / ".config" / "naim";
  }
#endif
  return std::nullopt;
}

}  // namespace naim::client
