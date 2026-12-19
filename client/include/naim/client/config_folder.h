#pragma once

#include <filesystem>
#include <optional>

namespace naim::client {

// The folder with the files of a user for the command line programs.
class ConfigFolder final {
 public:
  // "naim" in $XDG_CONFIG_HOME or in ~/.config. nullopt: the user has no home
  // folder. The folder can be missing.
  static std::optional<std::filesystem::path> Find();
};

}  // namespace naim::client
