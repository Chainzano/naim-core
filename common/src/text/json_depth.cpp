#include "naim/text/json_depth.h"

namespace naim {

namespace {

constexpr std::string_view kOutsideStrings = " \t\r\n,:+-.0123456789eEtrufalsn";
constexpr std::string_view kByteOrderMark = "\xEF\xBB\xBF";

}  // namespace

bool JsonDepth::IsTooDeep(std::string_view text) {
  // The JSON library skips this mark at the start.
  if (text.starts_with(kByteOrderMark)) {
    text.remove_prefix(kByteOrderMark.size());
  }
  std::size_t level = 0;
  bool in_string = false;
  bool escaped = false;
  for (const char letter : text) {
    if (escaped) {
      escaped = false;
    } else if (in_string) {
      escaped = letter == '\\';
      in_string = letter != '"';
    } else if (letter == '"') {
      in_string = true;
    } else if (letter == '[' || letter == '{') {
      if (++level > kMaxLevels) {
        return true;
      }
    } else if (letter == ']' || letter == '}') {
      if (level <= 1) {
        return false;
      }
      --level;
    } else if (!kOutsideStrings.contains(letter)) {
      return false;
    }
  }
  return false;
}

}  // namespace naim
