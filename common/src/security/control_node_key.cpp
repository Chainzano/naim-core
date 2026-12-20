#include "naim/security/control_node_key.h"

#include <fstream>
#include <stdexcept>

#include "naim/security/crypto_utils.h"

namespace naim {

std::filesystem::path ControlNodeKey::PublicKeyFile(const std::filesystem::path& state_root) {
  return state_root / "keys" / "controller.pub.b64";
}

std::string ControlNodeKey::Fingerprint(const std::filesystem::path& state_root) {
  const auto path = PublicKeyFile(state_root);
  if (!std::filesystem::exists(path)) {
    return {};
  }
  std::ifstream file(path);
  std::string key;
  std::string more;
  if (!(file >> key) || file >> more) {
    throw std::runtime_error("failed to read the key of the control node '" + path.string() + "'");
  }
  return ComputeKeyFingerprintHex(key);
}

}  // namespace naim
