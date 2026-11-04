#pragma once

#include <stdexcept>
#include <nlohmann/json.hpp>

namespace naim::runtime {

class PromptTokenBudgetError : public std::runtime_error {
 public:
  PromptTokenBudgetError(int status, nlohmann::json error);
  int status_code;
  nlohmann::json payload;
};

}  // namespace naim::runtime
