#pragma once

#include <algorithm>
#include <limits>
#include <nlohmann/json.hpp>
#include <string>

#include "naim/state/models.h"

namespace naim::controller {

inline int KnowledgeContextBudget(const DesiredState &state) {
  const int plane_budget =
      state.knowledge ? state.knowledge->context_policy.token_budget : 12000;
  return state.interaction && state.interaction->knowledge_context_token_budget
             ? std::min(plane_budget,
                        *state.interaction->knowledge_context_token_budget)
             : plane_budget;
}

inline std::size_t KnowledgeInstructionBudget(const DesiredState &state) {
  return state.interaction && state.interaction->knowledge_context_token_budget
             ? static_cast<std::size_t>(KnowledgeContextBudget(state))
             : std::numeric_limits<std::size_t>::max();
}

// A byte cap is conservative for byte-fallback tokenizers. The final prompt
// tokenizer still checks the complete request, including Skills and messages.
inline std::string BuildKnowledgeInstruction(const nlohmann::json &payload,
                                             std::size_t byte_budget,
                                             std::vector<std::string>* included_block_ids = nullptr) {
  const auto context = payload.value("context", nlohmann::json::array());
  if (!context.is_array() || context.empty())
    return {};
  std::string instruction = "Knowledge Base context: use the following "
                            "canonical knowledge snippets when "
                            "they are relevant. Preserve provenance and do not "
                            "invent facts outside this context.";
  constexpr std::string_view omitted =
      "\n[Knowledge context omitted to fit budget]";
  if (byte_budget < instruction.size() + omitted.size())
    return {};
  const auto limit = byte_budget - omitted.size();
  bool reduced = false;
  unsigned index = 0;
  for (const auto &item : context) {
    if (!item.is_object())
      continue;
    const auto header =
        "\n\n[" + std::to_string(index + 1) + "] " +
        item.value("title",
                   item.value("knowledge_id", std::string("knowledge"))) +
        "\nknowledge_id: " + item.value("knowledge_id", std::string{}) +
        "\nblock_id: " + item.value("block_id", std::string{}) + "\ntext: ";
    if (header.size() >= limit - instruction.size()) {
      reduced = true;
      continue;
    }
    auto text = item.value("text", std::string{});
    const auto available = limit - instruction.size() - header.size();
    if (text.size() > available) {
      auto end = available;
      while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xc0) == 0x80)
        --end;
      text.resize(end);
      reduced = true;
    }
    instruction += header + text;
    if (included_block_ids && !text.empty()) included_block_ids->push_back(item.value("block_id", std::string{}));
    ++index;
  }
  if (reduced)
    instruction += omitted;
  return instruction;
}

} // namespace naim::controller
