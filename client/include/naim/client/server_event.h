#pragma once

#include <string>

namespace naim::client {

// One event of a stream of server-sent events.
struct ServerEvent {
  // The last id that the stream gave. Empty: no id.
  std::string id;
  std::string name = "message";
  std::string data;
};

}  // namespace naim::client
