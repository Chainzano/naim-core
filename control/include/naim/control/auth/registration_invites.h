#pragma once

#include <string>

#include "naim/security/crypto_utils.h"

namespace naim::controller {

// One format for every registration and recovery invite. The token is safe
// in a URL path. The controller keeps only its SHA-256 hash.
inline std::string NewRegistrationInviteToken() {
  return "naim_inv_" + naim::ComputeSha256Hex(naim::RandomTokenBase64(48));
}

inline constexpr int kRegistrationInviteLifetimeSeconds = 60 * 60;

}  // namespace naim::controller
