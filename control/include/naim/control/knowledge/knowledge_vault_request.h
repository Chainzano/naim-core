#pragma once

#include <string>

#include "naim/control/knowledge/knowledge_runtime_query.h"

namespace naim::controller {

// A request to a Knowledge Vault runtime. These are all the values of a
// caller that KnowledgeVaultService forwards. There is no field for other
// headers: the service makes the runtime headers from its typed contexts.
struct KnowledgeVaultRequest {
  std::string method;
  // The Knowledge Vault service. Empty selects kv_default.
  std::string service_id;
  KnowledgeRuntimeQuery query;
  std::string content_type;
  std::string body;
};

}  // namespace naim::controller
