#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include <unicode/stringpiece.h>
#include <unicode/unistr.h>

namespace naim {

inline std::string CaseFoldUtf8(std::string_view text) {
  auto folded = icu::UnicodeString::fromUTF8(
      icu::StringPiece(text.data(), static_cast<int32_t>(text.size())));
  folded.foldCase();
  std::string result;
  folded.toUTF8String(result);
  return result;
}

}  // namespace naim
