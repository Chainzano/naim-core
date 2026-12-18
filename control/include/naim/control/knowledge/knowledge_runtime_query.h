#pragma once

#include <map>
#include <string>

namespace naim::controller {

// The query parameters of a Knowledge Vault runtime request. It holds only
// the parameters that the runtime reads. All other parameters are dropped.
class KnowledgeRuntimeQuery final {
 public:
  KnowledgeRuntimeQuery() = default;
  explicit KnowledgeRuntimeQuery(const std::map<std::string, std::string>& params);

  // The query part of a runtime path with its "?", or an empty text.
  std::string Encoded() const;

 private:
  std::map<std::string, std::string> params_;
};

}  // namespace naim::controller
