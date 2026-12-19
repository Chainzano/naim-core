#pragma once

#include <cstddef>
#include <string_view>

namespace naim {

// The JSON library copies, writes and compares a value with recursion, so a
// very deep value ends the program: the stack of the thread is full. Measure a
// text of another program before the first use of its value.
class JsonDepth final {
 public:
  // The largest NAIM and product payloads have fewer than 20 levels.
  static constexpr std::size_t kMaxLevels = 128;

  // true: the text has more levels of objects and arrays than the limit. It
  // reads the text only up to the first byte that JSON cannot have there, so
  // audio and other binary data is not too deep.
  static bool IsTooDeep(std::string_view text);
};

}  // namespace naim
