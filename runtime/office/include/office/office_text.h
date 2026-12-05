#pragma once

#include <string>

#include "naim/knowledge/context_budget.h"

namespace naim::office {

// The first `limit` bytes of a text, cut at a UTF-8 character boundary, with
// "..." when the text is longer. A cut in a character makes the JSON invalid.
inline std::string Clip(const std::string& text, std::size_t limit) {
  return text.size() <= limit ? text
                              : naim::knowledge::ContextUtf8Prefix(text, limit) + "...";
}

}  // namespace naim::office
