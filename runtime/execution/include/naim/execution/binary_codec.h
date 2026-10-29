#pragma once
#include <cstddef>
#include <string>
#include <string_view>

namespace naim::execution {
// Canonical RFC 4648 Base64. The decoder checks the bound before allocation.
std::string encode_binary_base64(std::string_view bytes);
std::string decode_binary_base64(std::string_view text,
                                 std::size_t maximum = 256 * 1024);
} // namespace naim::execution
