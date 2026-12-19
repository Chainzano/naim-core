#pragma once

#include <chrono>
#include <cstddef>
#include <string>

namespace naim::client {

struct ClientOptions {
  std::chrono::milliseconds connect_timeout{30000};
  // For the complete request. 0: no limit, because some operations are slow.
  std::chrono::milliseconds timeout{0};
  std::size_t max_response_bytes = 64 * 1024 * 1024;
  // PEM file with the certificate authorities. Empty: those of the system.
  std::string ca_file = {};
};

}  // namespace naim::client
