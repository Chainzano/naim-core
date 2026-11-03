#include "http/scoped_interaction_client_cancellation.h"

#include <stdexcept>

thread_local naim::platform::SocketHandle
    ScopedInteractionClientCancellation::current_client_ =
        naim::platform::kInvalidSocket;

ScopedInteractionClientCancellation::ScopedInteractionClientCancellation(
    naim::platform::SocketHandle fd)
    : previous_(current_client_) {
  current_client_ = fd;
}

ScopedInteractionClientCancellation::~ScopedInteractionClientCancellation() {
  current_client_ = previous_;
}

bool ScopedInteractionClientCancellation::Disconnected() {
  if (!naim::platform::IsSocketValid(current_client_))
    return false;
  naim::platform::PollFd p{};
  p.fd = current_client_;
  p.events = POLLIN;
  const auto ready = naim::platform::Poll(&p, 1, 0);
  if (ready < 0 && naim::platform::LastSocketErrorWasInterrupted())
    return false;
  if (ready < 0 || (ready > 0 && (p.revents & (POLLHUP | POLLERR | POLLNVAL))))
    return true;
  if (ready > 0 && (p.revents & POLLIN)) {
    char byte;
    // The complete streaming HTTP request is already parsed. Additional
    // bytes are unsupported pipelining and must not conceal a later FIN.
    return naim::platform::ReceiveSocket(current_client_, &byte, 1, MSG_PEEK) >=
           0;
  }
  return false;
}

void ScopedInteractionClientCancellation::Check() {
  if (Disconnected())
    throw std::runtime_error("Interaction client disconnected");
}

void ScopedInteractionClientCancellation::WaitForRead(
    naim::platform::SocketHandle fd) {
  if (!naim::platform::IsSocketValid(current_client_))
    return;
  for (;;) {
    Check();
    naim::platform::PollFd p{};
    p.fd = fd;
    p.events = POLLIN;
    const auto ready = naim::platform::Poll(&p, 1, 100);
    if (ready < 0 && naim::platform::LastSocketErrorWasInterrupted())
      continue;
    if (ready < 0)
      throw std::runtime_error("Interaction upstream poll failed");
    if (ready > 0)
      return;
  }
}
