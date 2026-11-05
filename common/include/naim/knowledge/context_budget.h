#pragma once
#include <algorithm>
#include <nlohmann/json.hpp>
#include <string>

namespace naim::knowledge {
inline int EstimateContextTokens(const nlohmann::json &value) {
  const auto bytes =
      value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace)
          .size();
  return std::max(1, static_cast<int>((bytes + 3) / 4));
}
inline std::string ContextUtf8Prefix(std::string text, std::size_t bytes) {
  if (text.size() <= bytes)
    return text;
  while (bytes > 0 && (static_cast<unsigned char>(text[bytes]) & 0xc0) == 0x80)
    --bytes;
  text.resize(bytes);
  return text;
}
} // namespace naim::knowledge
