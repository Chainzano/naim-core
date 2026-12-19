#pragma once

#include "naim/client/server_event.h"

namespace naim::client {

// Takes the events of Client::Stream, in the thread of the caller. An
// exception of a function ends the stream and goes to the caller.
class EventHandler {
 public:
  virtual ~EventHandler() = default;

  // false: end the stream.
  virtual bool OnEvent(const ServerEvent& event) = 0;
  // The client asks often, and also about each second while nothing comes, so
  // the function must be fast. false: end the stream.
  virtual bool KeepWaiting() { return true; }
};

}  // namespace naim::client
