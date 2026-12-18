#pragma once

#include <map>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"
#include "naim/state/models.h"

namespace naim::controller {

// Sends one request of the office reflection to the Knowledge Vault runtime
// of a plane: `path` is a runtime path (for example /v1/structure-scan),
// `body` is null for a request without a body, and `query` holds the query
// parameters. The request has no protected
// scope, so the runtime shows no private data.
class PlaneReflectionKnowledgeTransport {
 public:
  virtual ~PlaneReflectionKnowledgeTransport() = default;
  virtual HttpResponse Send(const std::string& db_path, const naim::DesiredState& state,
                            const std::string& method, const std::string& path,
                            const nlohmann::json& body,
                            const std::map<std::string, std::string>& query) const = 0;
};

}  // namespace naim::controller
