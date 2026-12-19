#pragma once

#include <string>

#include "naim/http/controller_http_transport.h"

namespace naim::controller {

// GET requests to the public Hugging Face Hub, without an account. The host is
// fixed. A redirect is not followed: its address is in the header "location".
class HuggingFaceHubTransport final {
 public:
  // `path` is an encoded absolute path with its query. Throws
  // std::runtime_error when the Hub does not give a complete answer in the
  // time and size limits.
  static HttpResponse Get(const std::string& path);
  // `value` as one part of a path.
  static std::string Encode(const std::string& value);

 private:
  static void Initialize();
  static std::size_t Receive(char* bytes, std::size_t size, std::size_t count, void* output);
};

}  // namespace naim::controller
