#include "naim/control/knowledge/knowledge_runtime_query.h"

#include "naim/http/controller_http_server_support.h"

namespace naim::controller {

KnowledgeRuntimeQuery::KnowledgeRuntimeQuery(const std::map<std::string, std::string>& params) {
  for (const auto* key :
       {"checkpoint_sequence", "plane_id", "selected_knowledge_ids", "status", "term"}) {
    if (const auto found = params.find(key); found != params.end()) {
      params_.insert(*found);
    }
  }
}

std::string KnowledgeRuntimeQuery::Encoded() const {
  std::string encoded;
  for (const auto& [key, value] : params_) {
    encoded += encoded.empty() ? "?" : "&";
    encoded += key + "=" + ControllerHttpServerSupport::UrlEncode(value);
  }
  return encoded;
}

}  // namespace naim::controller
