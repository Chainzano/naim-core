#pragma once

#include <nlohmann/json.hpp>

namespace naim::controller {

// Compare the decrypted routing fields with the verified outer envelope.
inline bool MatchesTaskEnvelope(const nlohmann::json &message,
                                const nlohmann::json &envelope) {
  for (const auto *field : {"protocol", "from", "to", "nonce"}) {
    const auto inner = message.find(field);
    const auto outer = envelope.find(field);
    if (inner == message.end() || outer == envelope.end() ||
        !inner->is_string() || *inner != *outer)
      return false;
  }
  return true;
}

} // namespace naim::controller
