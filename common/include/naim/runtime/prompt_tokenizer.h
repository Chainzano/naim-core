#pragma once

#include <nlohmann/json_fwd.hpp>

namespace naim::runtime {

class PromptTokenizer {
 public:
  virtual ~PromptTokenizer();
  virtual nlohmann::json Tokenize(const nlohmann::json& input) const = 0;
  virtual nlohmann::json ApplyTemplate(const nlohmann::json& input) const = 0;
  virtual nlohmann::json Properties() const = 0;
};

}  // namespace naim::runtime
