#include "naim/control/office/vault_reflection_knowledge_transport.h"

#include "naim/control/knowledge/knowledge_vault_service.h"

namespace naim::controller {

HttpResponse VaultReflectionKnowledgeTransport::Send(const std::string& db_path,
                                                     const naim::DesiredState& state,
                                                     const std::string& method,
                                                     const std::string& path,
                                                     const nlohmann::json& body,
                                                     const std::map<std::string, std::string>& query) const {
  HttpRequest request;
  request.method = method;
  request.headers["Content-Type"] = "application/json";
  const auto service_id = state.knowledge ? state.knowledge->service_id : std::string();
  for (const auto& [key, value] : query) request.query_params[key] = value;
  request.query_params["service_id"] = service_id.empty() ? "kv_default" : service_id;
  if (!body.is_null()) request.body = body.dump();
  return KnowledgeVaultService().ProxyOwnerRequest(db_path, request, path, kTimeoutMs, {});
}

}  // namespace naim::controller
