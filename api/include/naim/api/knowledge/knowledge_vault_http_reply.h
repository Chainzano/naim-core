#pragma once

#include <nlohmann/json.hpp>

#include "naim/control/infra/service_result.h"
#include "naim/control/knowledge/knowledge_vault_result.h"
#include "naim/http/controller_http_transport.h"

namespace naim::controller {

// The JSON responses of the Knowledge Vault and reflection HTTP routes. The
// body is the payload only, without the fields that HttpMessageSupport adds.
class KnowledgeVaultHttpReply final {
 public:
  // The response of an operation result.
  static HttpResponse Of(const ServiceResult& result);
  // The answer of the vault, or the response of the result of the controller.
  static HttpResponse Of(const KnowledgeVaultResult& result);
  // A response with a given payload, for a route error.
  static HttpResponse Payload(int status_code, const nlohmann::json& payload);
};

}  // namespace naim::controller
