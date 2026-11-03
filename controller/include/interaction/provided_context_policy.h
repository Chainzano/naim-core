#pragma once

#include <nlohmann/json_fwd.hpp>

namespace naim::controller {

// Context ownership is independent of generation policy and tool authority.
// This mode admits supplied data only; it never resolves external references.
class ProvidedContextPolicy final {
public:
  bool IsProvidedOnly(const nlohmann::json &payload) const;
  void Validate(const nlohmann::json &payload) const;
};

} // namespace naim::controller
