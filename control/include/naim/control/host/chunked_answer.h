#pragma once

#include <string>

#include "naim/http/controller_http_transport.h"

namespace naim::controller {

// A complete answer whose body still has the sizes of the HTTP chunks.
class ChunkedAnswer final {
 public:
  // Replaces the body of a chunked answer with its content and removes the
  // headers about the chunks. Throws std::runtime_error for a wrong body.
  static void Decode(HttpResponse& answer);

 private:
  static std::string Content(const std::string& encoded);
  static std::size_t ChunkSize(std::string text);
};

}  // namespace naim::controller
