#pragma once

#include "naim/control/infra/service_outcome.h"

namespace naim::controller {

// The numeric status code of each service outcome. Naim::Api sends it as the
// HTTP status. Some payloads also record it (for example the
// "ensure_status_code" field of a Knowledge Vault ensure result).
class ServiceOutcomeCode final {
public:
  static int Of(ServiceOutcome outcome);
};

} // namespace naim::controller
