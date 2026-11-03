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

private:
  static bool Disconnected();
  static void Check();
  static thread_local naim::platform::SocketHandle current_client_;
  naim::platform::SocketHandle previous_;
};
