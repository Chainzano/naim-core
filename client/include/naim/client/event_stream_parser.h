#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include "naim/client/event_handler.h"
#include "naim/client/server_event.h"

namespace naim::client {

// Reads a stream of server-sent events that comes in parts of any size. An
// event without its final empty line is not complete: the parser does not give
// it.
class EventStreamParser final {
 public:
  // `limit` is the largest size of one event in bytes. `last_event` is the
  // name or the data of the event that ends the stream. Empty: no event does.
  // The parser ignores the bytes after this event.
  EventStreamParser(EventHandler& handler, std::size_t limit, std::string last_event = {});

  // false: the handler ends the stream. Throws ClientTransportError for an
  // event that is too large.
  bool Read(std::string_view bytes);
  // true: the last event came.
  bool Complete() const { return complete_; }

 private:
  void Append(std::string_view bytes);
  // Takes the complete line in line_.
  bool EndLine();

  EventHandler& handler_;
  std::size_t limit_;
  std::string last_event_;
  std::string line_;
  std::string id_;
  std::string name_;
  // Each line of the data has "\n" at its end.
  std::string data_;
  bool first_line_ = true;
  bool complete_ = false;
  // The last byte was "\r". A "\n" after it is the same end of the line.
  bool after_return_ = false;
};

}  // namespace naim::client
