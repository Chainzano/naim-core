#pragma once

#include <filesystem>
#include <string>

namespace naim {

// The public key that names a control node. The installation makes it in the
// folder that also has the database of the control node.
class ControlNodeKey final {
 public:
  static std::filesystem::path PublicKeyFile(const std::filesystem::path& state_root);

  // Empty if the control node has no key, for example a server that started with
  // only a database. Throws if the file does not have one good public key.
  static std::string Fingerprint(const std::filesystem::path& state_root);
};

}  // namespace naim
