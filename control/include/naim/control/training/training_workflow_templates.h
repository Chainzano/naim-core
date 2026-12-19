#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace naim::controller {

// The ready workflow graphs. A client makes a draft from one of them without a change.
class TrainingWorkflowTemplates final {
 public:
  using Json = nlohmann::json;

  // `blocks` are the blocks of TrainingWorkflowCatalog. The settings get their default values.
  static Json Of(const Json& blocks);

 private:
  explicit TrainingWorkflowTemplates(const Json& blocks);

  Json Template(const std::string& id,
                const std::string& name,
                const std::string& training_method,
                const std::string& evaluation_method) const;
  Json Node(const std::string& id, const std::string& type, int level, int row) const;
  static Json Edge(const std::string& source, const std::string& target, const std::string& input);

  const Json& blocks_;
};

}  // namespace naim::controller
