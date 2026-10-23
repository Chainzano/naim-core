#pragma once

#include "connector_proxy_server.h"
#include "http/controller_http_types.h"
#include "naim/core/platform_compat.h"
#include <http/controller_http_transport.h>
#include <nlohmann/json_fwd.hpp>
#include <atomic>
#include <stdexcept>
#include <vector>
#include <connector.h>

namespace naim {
namespace connector_server {

class ConnectorServer final {
public:
  explicit ConnectorServer(ConnectorRuntimeConfig config);
  ~ConnectorServer();

  ConnectorServer(const ConnectorServer&) = delete;
  ConnectorServer& operator=(const ConnectorServer&) = delete;

  int Run();
  void RequestStop();

private:
  class ApiError final : public std::runtime_error {
  public:
    ApiError(int status, std::string code, std::string message);
    int status() const { return status_; }
    const std::string& code() const { return code_; }

  private:
    int status_;
    std::string code_;
  };

  void AcceptLoop();
  void HandleNode(naim::platform::SocketHandle node_fd);
  HttpResponse HandleRequest(const HttpRequest& request);
  HttpResponse HandleGet(const HttpRequest& request);
  HttpResponse HandlePost(const HttpRequest& request);
  HttpResponse HandlePut(const HttpRequest& request);
  HttpResponse HandleDelete(const HttpRequest& request);
  std::vector<std::string> SplitPath(const std::string& path) const;
  static nlohmann::json ParseJsonBody(const HttpRequest& request);
  HttpResponse BuildJsonResponse(int status_code, const nlohmann::json& payload) const;

  ConnectorRuntimeConfig config_;
  ConnectorProxyServer proxy_;
  std::atomic<bool> stop_requested_{false};
  naim::platform::SocketHandle listen_fd_ = -1;
};

}
}