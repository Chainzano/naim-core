#include "naim/client/sha256.h"

#include <openssl/evp.h>

#include <array>
#include <format>
#include <stdexcept>

namespace naim::client {

Sha256::Sha256() : context_(EVP_MD_CTX_new(), EVP_MD_CTX_free) {
  if (!context_ || EVP_DigestInit_ex(context_.get(), EVP_sha256(), nullptr) != 1) {
    throw std::runtime_error("Cannot start the SHA-256 of a file.");
  }
}

void Sha256::Update(const std::string_view bytes) {
  if (EVP_DigestUpdate(context_.get(), bytes.data(), bytes.size()) != 1) {
    throw std::runtime_error("Cannot calculate the SHA-256 of a file.");
  }
}

std::string Sha256::Hex() const {
  // The end of a calculation closes it, so this function ends a copy.
  const Sha256 copy;
  std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  unsigned int size = 0;
  if (EVP_MD_CTX_copy_ex(copy.context_.get(), context_.get()) != 1 ||
      EVP_DigestFinal_ex(copy.context_.get(), digest.data(), &size) != 1) {
    throw std::runtime_error("Cannot calculate the SHA-256 of a file.");
  }
  std::string hex;
  for (unsigned int index = 0; index < size; ++index) {
    hex += std::format("{:02x}", digest[index]);
  }
  return hex;
}

std::string Sha256::Of(const std::string_view bytes) {
  Sha256 hash;
  hash.Update(bytes);
  return hash.Hex();
}

}  // namespace naim::client
