#include "naim/execution/binary_codec.h"
#include <openssl/evp.h>
#include <stdexcept>

namespace naim::execution {
std::string encode_binary_base64(std::string_view bytes) {
  if (bytes.size() > 64ULL * 1024 * 1024)
    throw std::runtime_error("Binary payload exceeds the transport policy");
  if (bytes.empty())
    return {};
  std::string encoded(4 * ((bytes.size() + 2) / 3) + 1, '\0');
  const auto size =
      EVP_EncodeBlock(reinterpret_cast<unsigned char *>(encoded.data()),
                      reinterpret_cast<const unsigned char *>(bytes.data()),
                      static_cast<int>(bytes.size()));
  if (size < 0)
    throw std::runtime_error("Binary bytes could not be encoded");
  encoded.resize(static_cast<std::size_t>(size));
  return encoded;
}
std::string decode_binary_base64(std::string_view text, std::size_t maximum) {
  if (maximum > 64ULL * 1024 * 1024)
    throw std::runtime_error("Invalid binary payload policy");
  if (text.empty())
    return {};
  if (text.size() % 4 != 0 || text.size() > 4 * ((maximum + 2) / 3))
    throw std::runtime_error("Invalid binary Base64 or control frame size");
  std::string bytes(3 * (text.size() / 4), '\0');
  const auto size =
      EVP_DecodeBlock(reinterpret_cast<unsigned char *>(bytes.data()),
                      reinterpret_cast<const unsigned char *>(text.data()),
                      static_cast<int>(text.size()));
  const std::size_t padding =
      (text.back() == '=') + (text.size() > 1 && text[text.size() - 2] == '=');
  if (size < 0 || static_cast<std::size_t>(size) < padding)
    throw std::runtime_error("Invalid binary Base64");
  bytes.resize(static_cast<std::size_t>(size) - padding);
  if (bytes.size() > maximum || encode_binary_base64(bytes) != text)
    throw std::runtime_error("Invalid binary Base64 or control frame size");
  return bytes;
}
} // namespace naim::execution
