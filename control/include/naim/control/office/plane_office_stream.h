#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

#include "naim/control/office/office_stream_sink.h"
#include "naim/control/office/office_transport.h"
#include "naim/http/controller_http_transport.h"

namespace naim::controller {

// GET /api/v1/planes/<plane>/office/stream: the events of a plane office as
// Server-Sent Events. Each office event is a frame with the id of its
// sequence number and the name "office.<kind>". An "office.state" frame with
// the office state comes first and after each group of events. A client
// continues after a break with the "after" query parameter or Last-Event-ID.
// The stream is read-only: it sends only GET requests to the office.
// In Naim::Api, PlaneOfficeStreamRequest reads the request and
// PlaneOfficeStreamServer sends the stream to the client socket.
class PlaneOfficeStream final {
 public:
  static constexpr int kWaitMs = 15000;
  static constexpr int kBatchLimit = 200;
  static constexpr auto kPollInterval = std::chrono::seconds(1);
  static constexpr auto kKeepAlive = std::chrono::seconds(15);

  // Sends the events after `after` until the client is gone or the office
  // fails. An office failure is sent as an "office.error" frame.
  void Run(OfficeTransport& transport, OfficeStreamSink& sink, std::int64_t after) const;
};

}  // namespace naim::controller
