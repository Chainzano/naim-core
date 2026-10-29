#include "naim/runtime/prompt_token_budget_error.h"

#include <string>
#include <utility>

namespace naim::runtime {
PromptTokenBudgetError::PromptTokenBudgetError(int status, nlohmann::json error)
    : std::runtime_error(error.at("code").get<std::string>()),
      status_code(status), payload{{"error", std::move(error)}} {}
}  // namespace naim::runtime
