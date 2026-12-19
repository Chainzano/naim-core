#pragma once

#include <functional>

#include "naim/core/platform_compat.h"

namespace naim {

// Bind the downstream connection to tokenizer and upstream reads on this
// thread. A request without a client connection (a background job) binds a
// stop check instead: the reads end when it returns true.
class ScopedInteractionClientCancellation {
public:
  explicit ScopedInteractionClientCancellation(naim::platform::SocketHandle fd);
  explicit ScopedInteractionClientCancellation(const std::function<bool()> &stop);
  ~ScopedInteractionClientCancellation();
  ScopedInteractionClientCancellation(
      const ScopedInteractionClientCancellation &) = delete;
  ScopedInteractionClientCancellation &
  operator=(const ScopedInteractionClientCancellation &) = delete;
  static void WaitForRead(naim::platform::SocketHandle fd);
  static void Check();
  static bool Active() {
    return naim::platform::IsSocketValid(current_client_) || current_stop_ != nullptr;
  }

private:
  friend class ScopedInteractionClientDetach;
  static bool Disconnected();
  static thread_local naim::platform::SocketHandle current_client_;
  static thread_local const std::function<bool()> *current_stop_;
  naim::platform::SocketHandle previous_;
  const std::function<bool()> *previous_stop_;
};

// Unbind the downstream connection and the stop check on this thread. Use it
// for work that must also end after the client leaves, for example the
// release of an office turn.
class ScopedInteractionClientDetach {
public:
  ScopedInteractionClientDetach();
  ~ScopedInteractionClientDetach();
  ScopedInteractionClientDetach(const ScopedInteractionClientDetach &) = delete;
  ScopedInteractionClientDetach &
  operator=(const ScopedInteractionClientDetach &) = delete;

private:
  naim::platform::SocketHandle previous_;
  const std::function<bool()> *previous_stop_;
};

}  // namespace naim
