#pragma once

#include <memory>
#include <string>
#include <string_view>

struct evp_md_ctx_st;

namespace naim::client {

// The SHA-256 of bytes that come in parts. It throws std::runtime_error when
// OpenSSL fails.
class Sha256 final {
 public:
  Sha256();

  void Update(std::string_view bytes);
  // The hash of all bytes until now, in lower case. More bytes can follow.
  std::string Hex() const;
  static std::string Of(std::string_view bytes);

 private:
  std::unique_ptr<evp_md_ctx_st, void (*)(evp_md_ctx_st*)> context_;
};

}  // namespace naim::client
