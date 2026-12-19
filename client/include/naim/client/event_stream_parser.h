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
  // `limit` is the largest size of one event in bytes.
  EventStreamParser(EventHandler& handler, std::size_t limit);

  // false: the handler ends the stream. Throws ClientTransportError for an
  // event that is too large.
  bool Read(std::string_view bytes);
  // false: the bytes ended in the middle of an event.
  bool Complete() const;

 private:
  void Append(std::string_view bytes);
  // Takes the complete line in line_.
  bool EndLine();

  EventHandler& handler_;
  std::size_t limit_;
  std::string line_;
  std::string id_;
  std::string name_;
  // Each line of the data has "\n" at its end.
  std::string data_;
  bool first_line_ = true;
  // A field came after the last empty line.
  bool in_event_ = false;
  // The last byte was "\r". A "\n" after it is the same end of the line.
  bool after_return_ = false;
};

}  // namespace naim::client
