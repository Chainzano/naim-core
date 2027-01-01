#pragma once

#include <functional>
#include <map>
#include <string>

namespace naim::controller {

struct InteractionStreamingUpstreamConnection {
  bool chunked_transfer = false;
  std::map<std::string, std::string> headers;
  std::string initial_body;
  std::function<std::string()> read_next_chunk;
  std::function<void()> close;
  std::function<void()> complete;
};

}  // namespace naim::controller
