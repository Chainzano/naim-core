#include "naim/control/office/vault_reflection_knowledge_transport.h"

#include "naim/control/knowledge/knowledge_vault_service.h"

namespace naim::controller {

HttpResponse VaultReflectionKnowledgeTransport::Send(const std::string& db_path,
                                                     const naim::DesiredState& state,
                                                     const std::string& method,
                                                     const std::string& path,
                                                     const nlohmann::json& body,
                                                     const std::map<std::string, std::string>& query) const {
  KnowledgeVaultRequest request;
  request.method = method;
  request.service_id = state.knowledge ? state.knowledge->service_id : std::string();
  request.query = KnowledgeRuntimeQuery(query);
  request.content_type = "application/json";
  if (!body.is_null()) request.body = body.dump();
  return KnowledgeVaultService(settings_)
      .ProxyOwnerRequest(db_path, request, path, kTimeoutMs, {})
      .runtime.AsAnswer();
}

}  // namespace naim::controller
