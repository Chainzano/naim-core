#pragma once

#include <string>

namespace naim::launcher {

// A node that a control node accepts without an onboarding key.
struct HostdRegistrationOptions {
  std::string db_path;
  std::string node_name;
  // The key in base64, or a file with it.
  std::string public_key;
  std::string advertised_address;
  std::string controller_fingerprint;
  std::string transport_mode = "out";
  std::string execution_mode = "mixed";
  // The command that registers the node. The event and the status show it.
  std::string source;
};

}  // namespace naim::launcher
