#pragma once

#include "naim/core/platform_compat.h"

// Bind the downstream connection to tokenizer and upstream reads on this
// thread.
class ScopedInteractionClientCancellation {
public:
  explicit ScopedInteractionClientCancellation(naim::platform::SocketHandle fd);
  ~ScopedInteractionClientCancellation();
  ScopedInteractionClientCancellation(
      const ScopedInteractionClientCancellation &) = delete;
  ScopedInteractionClientCancellation &
  operator=(const ScopedInteractionClientCancellation &) = delete;
  static void WaitForRead(naim::platform::SocketHandle fd);
  static void Check();
  static bool Active() { return naim::platform::IsSocketValid(current_client_); }

private:
  static bool Disconnected();
  static thread_local naim::platform::SocketHandle current_client_;
  naim::platform::SocketHandle previous_;
};
