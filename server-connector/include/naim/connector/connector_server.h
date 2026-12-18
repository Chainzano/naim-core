#pragma once

#include "naim/connector/connector_relay.h"
#include "naim/connector/connector_runtime_config.h"
#include "naim/core/bounded_http_socket.h"
#include <atomic>
#include <memory>
#include <thread>
#include <vector>

namespace naim::connector_server {
class ConnectorServer final {
public:
  explicit ConnectorServer(ConnectorRuntimeConfig config);
  ~ConnectorServer();
  int Run();
  void RequestStop();

private:
  void HandleNode(naim::platform::SocketHandle socket);
  ConnectorRuntimeConfig config_;
  std::unique_ptr<ConnectorRelay> relay_;
  std::atomic<bool> stop_requested_{false};
  naim::platform::SocketHandle listen_fd_ = naim::platform::kInvalidSocket;
  naim::core::ActiveConnectionLimiter connections_{32};
  struct Worker {
    std::shared_ptr<std::atomic<bool>> done;
    std::jthread thread;
  };
  std::vector<Worker> workers_;
};
} // namespace naim::connector_server
