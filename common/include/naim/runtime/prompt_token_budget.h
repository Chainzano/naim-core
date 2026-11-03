#pragma once

#include <cstdint>
#include <nlohmann/json_fwd.hpp>

#include "naim/runtime/prompt_tokenizer.h"

namespace naim::runtime {

class PromptTokenBudget final {
 public:
  explicit PromptTokenBudget(const PromptTokenizer& tokenizer);
  // Measures the actual provider template without generating or storing text.
  nlohmann::json Inspect(const nlohmann::json &payload,
                         std::int64_t model_context = 0) const;
  nlohmann::json Prepare(nlohmann::json payload, std::int64_t model_context = 0) const;

 private:
  const PromptTokenizer& tokenizer_;
};

}  // namespace naim::runtime
