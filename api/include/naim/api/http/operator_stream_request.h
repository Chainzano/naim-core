#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "naim/http/controller_http_types.h"

namespace naim::controller {

// Reads the query and the Last-Event-ID header of an operator event stream. The
// query has priority over the header. A value that is not a whole number gives
// no request: the server refuses the stream.
class OperatorStreamRequest final {
 public:
  struct Events {
    std::optional<std::string> plane_name;
    std::optional<std::string> node_name;
    std::optional<std::string> worker_name;
    std::optional<std::string> category;
    int limit = 100;
    // The last event that the client has, 0 for a new client.
    int last_event_id = 0;
  };
  struct Telemetry {
    std::optional<std::string> plane_name;
    // The last frame that the client has, 0 for a new client.
    std::uint64_t last_sequence = 0;
  };

  static std::optional<Events> ReadEvents(const HttpRequest& request);
  static std::optional<Telemetry> ReadTelemetry(const HttpRequest& request);

 private:
  // An empty value is the same as no value.
  static std::optional<std::string> FindQuery(const HttpRequest& request, const std::string& key);
  static std::optional<std::string> FindQueryOrLastEvent(const HttpRequest& request,
                                                         const std::string& key);
  // Writes the number of `text`, and keeps `value` when there is no text.
  // false: the text is not a whole number from 0 to the limit of the type.
  template <typename Number>
  static bool ReadNumber(const std::optional<std::string>& text, Number& value);
};

}  // namespace naim::controller
