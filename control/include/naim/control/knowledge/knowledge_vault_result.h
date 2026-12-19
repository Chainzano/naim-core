#pragma once

#include <string>

#include "naim/control/infra/runtime_result.h"

namespace naim::controller {

// The result of a request to a vault.
struct KnowledgeVaultResult {
  RuntimeResult runtime;
  // How the controller reached the vault: "direct-loopback",
  // "hostd-runtime-proxy" or "direct-http". Empty when there is no vault.
  std::string transport;
};

}  // namespace naim::controller
