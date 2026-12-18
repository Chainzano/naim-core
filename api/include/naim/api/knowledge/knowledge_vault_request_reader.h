#pragma once

#include "naim/control/knowledge/knowledge_vault_request.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// Reads the values of an HTTP request that go to a Knowledge Vault runtime.
class KnowledgeVaultRequestReader final {
 public:
  static KnowledgeVaultRequest From(const HttpRequest& request);
};

}  // namespace naim::controller
