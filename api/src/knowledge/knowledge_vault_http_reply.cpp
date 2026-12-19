#include "naim/api/knowledge/knowledge_vault_http_reply.h"

#include "naim/control/infra/service_outcome_code.h"

namespace naim::controller {

HttpResponse KnowledgeVaultHttpReply::Of(const ServiceResult& result) {
  return Payload(ServiceOutcomeCode::Of(result.outcome), result.payload);
}

HttpResponse KnowledgeVaultHttpReply::Of(const KnowledgeVaultResult& result) {
  const auto* local = result.runtime.local();
  auto response = local == nullptr ? result.runtime.AsAnswer() : Of(*local);
  if (!result.transport.empty()) {
    response.headers["x-naim-knowledge-transport"] = result.transport;
  }
  return response;
}

HttpResponse KnowledgeVaultHttpReply::Payload(int status_code, const nlohmann::json& payload) {
  HttpResponse response;
  response.status_code = status_code;
  response.content_type = "application/json";
  response.body = payload.dump();
  response.headers["Cache-Control"] = "no-store";
  return response;
}

}  // namespace naim::controller
