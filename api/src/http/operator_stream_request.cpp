#include "naim/api/http/operator_stream_request.h"

#include <charconv>
#include <limits>
#include <system_error>

#include "naim/http/controller_http_server_support.h"

namespace naim::controller {

std::optional<OperatorStreamRequest::Events> OperatorStreamRequest::ReadEvents(
    const HttpRequest& request) {
  Events events{.plane_name = FindQuery(request, "plane"),
                .node_name = FindQuery(request, "node"),
                .worker_name = FindQuery(request, "worker"),
                .category = FindQuery(request, "category")};
  if (!ReadNumber(FindQuery(request, "limit"), events.limit) ||
      !ReadNumber(FindQueryOrLastEvent(request, "since_id"), events.last_event_id)) {
    return std::nullopt;
  }
  return events;
}

std::optional<OperatorStreamRequest::Telemetry> OperatorStreamRequest::ReadTelemetry(
    const HttpRequest& request) {
  Telemetry telemetry{.plane_name = FindQuery(request, "plane")};
  if (!ReadNumber(FindQueryOrLastEvent(request, "since_sequence"), telemetry.last_sequence)) {
    return std::nullopt;
  }
  return telemetry;
}

std::optional<std::string> OperatorStreamRequest::FindQuery(const HttpRequest& request,
                                                            const std::string& key) {
  const auto found = request.query_params.find(key);
  return found == request.query_params.end() || found->second.empty()
             ? std::nullopt
             : std::optional(found->second);
}

std::optional<std::string> OperatorStreamRequest::FindQueryOrLastEvent(const HttpRequest& request,
                                                                       const std::string& key) {
  auto value = FindQuery(request, key);
  return value.has_value()
             ? value
             : ControllerHttpServerSupport::FindHeaderString(request, "last-event-id");
}

template <typename Number>
bool OperatorStreamRequest::ReadNumber(const std::optional<std::string>& text, Number& value) {
  if (!text.has_value()) {
    return true;
  }
  std::uint64_t number = 0;
  const auto* end = text->data() + text->size();
  const auto result = std::from_chars(text->data(), end, number);
  if (result.ec != std::errc{} || result.ptr != end ||
      number > static_cast<std::uint64_t>(std::numeric_limits<Number>::max())) {
    return false;
  }
  value = static_cast<Number>(number);
  return true;
}

}  // namespace naim::controller
