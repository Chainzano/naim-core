#include "naim/client/event_stream_parser.h"

#include <utility>

#include "naim/client/client_transport_error.h"

namespace naim::client {

EventStreamParser::EventStreamParser(EventHandler& handler, const std::size_t limit,
                                     std::string last_event)
    : handler_(handler), limit_(limit), last_event_(std::move(last_event)) {}

bool EventStreamParser::Read(std::string_view bytes) {
  while (!bytes.empty()) {
    if (std::exchange(after_return_, false) && bytes.front() == '\n') {
      bytes.remove_prefix(1);
      continue;
    }
    const auto end = bytes.find_first_of("\r\n");
    Append(bytes.substr(0, end));
    if (end == std::string_view::npos) {
      return true;
    }
    after_return_ = bytes[end] == '\r';
    bytes.remove_prefix(end + 1);
    if (!EndLine()) {
      return false;
    }
  }
  return true;
}

void EventStreamParser::Append(const std::string_view bytes) {
  if (bytes.size() > limit_ || line_.size() + data_.size() > limit_ - bytes.size()) {
    throw ClientTransportError("An event of the controller is larger than the limit.");
  }
  line_.append(bytes);
}

bool EventStreamParser::EndLine() {
  std::string line = std::exchange(line_, {});
  if (std::exchange(first_line_, false) && line.starts_with("\xEF\xBB\xBF")) {
    line.erase(0, 3);
  }
  if (line.empty()) {
    auto name = std::exchange(name_, {});
    auto data = std::exchange(data_, {});
    if (data.empty()) {
      return true;
    }
    data.pop_back();
    const ServerEvent event{
        .id = id_, .name = name.empty() ? "message" : std::move(name), .data = std::move(data)};
    const bool last =
        !last_event_.empty() && (event.name == last_event_ || event.data == last_event_);
    return handler_.OnEvent(event) && !last;
  }
  // A line that starts with ":" is a comment. It has an empty field name.
  const auto colon = line.find(':');
  const auto field = line.substr(0, colon);
  auto value = colon == std::string::npos ? std::string{} : line.substr(colon + 1);
  if (value.starts_with(' ')) {
    value.erase(0, 1);
  }
  if (field == "data") {
    data_ += value + '\n';
  } else if (field == "event") {
    name_ = std::move(value);
  } else if (field == "id" && !value.contains('\0')) {
    id_ = std::move(value);
  }
  return true;
}

}  // namespace naim::client
