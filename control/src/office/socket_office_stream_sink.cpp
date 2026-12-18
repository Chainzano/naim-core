#include "naim/control/office/socket_office_stream_sink.h"

#include "naim/http/controller_network_manager.h"

namespace naim::controller {

SocketOfficeStreamSink::SocketOfficeStreamSink(naim::platform::SocketHandle client_fd)
    : client_fd_(client_fd) {}

bool SocketOfficeStreamSink::Start() {
  return ControllerNetworkManager::SendSseHeaders(client_fd_) &&
         ControllerNetworkManager::SendSseCommentFrame(client_fd_, " office connected");
}

bool SocketOfficeStreamSink::Event(std::int64_t id,
                                   const std::string& name,
                                   const std::string& data) {
  // Office sequence numbers stay far below the int range of the frame writer.
  return ControllerNetworkManager::SendSseEventFrame(client_fd_, static_cast<int>(id), name,
                                                     data);
}

bool SocketOfficeStreamSink::Comment(const std::string& text) {
  return ControllerNetworkManager::SendSseCommentFrame(client_fd_, text);
}

bool SocketOfficeStreamSink::Wait(std::chrono::milliseconds time) {
  const auto deadline = std::chrono::steady_clock::now() + time;
  for (;;) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                          deadline - std::chrono::steady_clock::now())
                          .count();
    naim::platform::PollFd fd_state{};
    fd_state.fd = client_fd_;
    fd_state.events = POLLIN | POLLERR | POLLHUP;
    const int result = naim::platform::Poll(&fd_state, 1, static_cast<int>(left > 0 ? left : 0));
    if (result < 0) {
      if (naim::platform::LastSocketErrorWasInterrupted()) {
        continue;
      }
      return false;
    }
    // A stream client sends nothing after its request: data, an error or the
    // end of the connection closes the stream.
    return result == 0;
  }
}

}  // namespace naim::controller
