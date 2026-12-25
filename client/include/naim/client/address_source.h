#pragma once

#include <optional>
#include <string>

namespace naim::client {

// Where a command line program finds the address of its controller.
class AddressSource final {
 public:
  // The option, or the variable NAIM_CONTROLLER, or the first folder with a
  // file "naim/controller" under XDG_CONFIG_HOME, HOME/.config or Windows APPDATA. Throws if the
  // folder cannot be read.
  static std::optional<std::string> Find(std::optional<std::string> option);

 private:
  static std::optional<std::string> ReadFile();
};

}  // namespace naim::client
