#pragma once

#include <filesystem>
#include <optional>

namespace naim::client {

// The folder with the files of a user for the command line programs.
class ConfigFolder final {
 public:
  // The naim folder under XDG_CONFIG_HOME, HOME/.config or Windows APPDATA.
  // The folder can be missing. Returns nullopt if no base folder is set.
  static std::optional<std::filesystem::path> Find();
};

}  // namespace naim::client
