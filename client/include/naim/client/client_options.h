#pragma once

#include <chrono>
#include <cstddef>
#include <string>

namespace naim::client {

struct ClientOptions {
  std::chrono::milliseconds connect_timeout{30000};
  // For the complete request. 0: no limit, because some operations are slow.
  // It is not for a stream of events.
  std::chrono::milliseconds timeout{0};
  // For a stream: the longest time without a byte from the controller, also
  // while the client connects. The client checks it about each second. 0: no
  // limit, because a stream can have no event for a long time.
  std::chrono::milliseconds stream_idle_timeout{0};
  // For the body of an answer, or for one event of a stream.
  std::size_t max_response_bytes = 64 * 1024 * 1024;
  // PEM file with the certificate authorities. Empty: those of the system.
  std::string ca_file = {};
};

}  // namespace naim::client
