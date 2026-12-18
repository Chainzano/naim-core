#pragma once

#include <nlohmann/json_fwd.hpp>

namespace naim::controller {

// Context ownership is independent of generation policy and tool authority.
// This mode admits supplied data only; it never resolves external references.
class ProvidedContextPolicy final {
public:
  bool IsProvidedOnly(const nlohmann::json &payload) const;
  // Checks the fields of a client request. A client key that starts with
  // `_naim` or `__naim` is refused like any other unknown field.
  void Validate(const nlohmann::json &payload) const;
  // Checks a payload that the controller built: the client fields as in
  // Validate, and the internal keys (`_naim*`, `__naim*`) that the controller
  // adds after it checked the client request, for example the applied
  // skills and the plane tools. Only the trusted controller envelope and
  // the controller itself call it.
  void ValidateControllerPayload(const nlohmann::json &payload) const;
};

} // namespace naim::controller
