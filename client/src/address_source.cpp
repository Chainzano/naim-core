#include "naim/client/address_source.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <utility>

#include "naim/client/config_folder.h"

namespace naim::client {

std::optional<std::string> AddressSource::Find(std::optional<std::string> option) {
  auto address = std::move(option);
  if (!address) {
    const char* variable = std::getenv("NAIM_CONTROLLER");
    address = variable != nullptr && *variable != '\0' ? variable : ReadFile();
  }
  if (address) {
    const auto first = address->find_first_not_of(" \t\r\n");
    const auto last = address->find_last_not_of(" \t\r\n");
    *address = first == std::string::npos ? "" : address->substr(first, last - first + 1);
  }
  return address;
}

std::optional<std::string> AddressSource::ReadFile() {
  const auto folder = ConfigFolder::Find();
  if (!folder) {
    return std::nullopt;
  }
  const auto path = *folder / "controller";
  // Throws if the folder cannot be read: a program must not use another
  // controller or a local database then.
  if (!std::filesystem::exists(path)) {
    return std::nullopt;
  }
  std::ifstream file(path);
  std::ostringstream text;
  text << file.rdbuf();
  if (text.str().find_first_not_of(" \t\r\n") == std::string::npos) {
    return std::nullopt;
  }
  return text.str();
}

}  // namespace naim::client
