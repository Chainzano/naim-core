#include "naim/api/knowledge/knowledge_vault_request_reader.h"

namespace naim::controller {

KnowledgeVaultRequest KnowledgeVaultRequestReader::From(const HttpRequest& request) {
  KnowledgeVaultRequest result;
  result.method = request.method;
  if (const auto selected = request.query_params.find("service_id");
      selected != request.query_params.end()) {
    result.service_id = selected->second;
  }
  result.query = KnowledgeRuntimeQuery(request.query_params);
  if (const auto content_type = request.headers.find("Content-Type");
      content_type != request.headers.end()) {
    result.content_type = content_type->second;
  }
  result.body = request.body;
  return result;
}

}  // namespace naim::controller
