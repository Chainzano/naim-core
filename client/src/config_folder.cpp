#include "naim/client/config_folder.h"

#include <cstdlib>

namespace naim::client {

std::optional<std::filesystem::path> ConfigFolder::Find() {
  if (const char* folder = std::getenv("XDG_CONFIG_HOME"); folder != nullptr && *folder != '\0') {
    return std::filesystem::path(folder) / "naim";
  }
  if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
    return std::filesystem::path(home) / ".config" / "naim";
  }
  return std::nullopt;
}

}  // namespace naim::client
