#pragma once

#include <chrono>
#include <cstdint>
#include <string>

namespace naim::controller {

// The client of an office event stream. Each call returns false when the
// client is gone; the stream then stops.
class OfficeStreamSink {
 public:
  virtual ~OfficeStreamSink() = default;
  virtual bool Event(std::int64_t id, const std::string& name, const std::string& data) = 0;
  virtual bool Comment(const std::string& text) = 0;
  // Waits for the given time while it watches the client.
  virtual bool Wait(std::chrono::milliseconds time) = 0;
};

}  // namespace naim::controller
