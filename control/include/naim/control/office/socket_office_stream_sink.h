#pragma once

#include <chrono>
#include <cstdint>
#include <string>

#include "naim/core/platform_compat.h"
#include "naim/control/office/office_stream_sink.h"

namespace naim::controller {

// Writes an office stream as Server-Sent Events to a client socket.
class SocketOfficeStreamSink final : public OfficeStreamSink {
 public:
  explicit SocketOfficeStreamSink(naim::platform::SocketHandle client_fd);
  bool Start();
  bool Event(std::int64_t id, const std::string& name, const std::string& data) override;
  bool Comment(const std::string& text) override;
  bool Wait(std::chrono::milliseconds time) override;

 private:
  naim::platform::SocketHandle client_fd_;
};

}  // namespace naim::controller
