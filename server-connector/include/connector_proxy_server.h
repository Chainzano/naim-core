#pragma once

#include "connector.h"
#include <connector_session.h>
#include "connector_store.h"
#include <nlohmann/json_fwd.hpp>
#include <memory>
#include <unordered_set>
#include <utility>
#include <vector>

using boost::asio::ip::tcp;

namespace naim {
namespace connector_server {

struct ConnectorRuntimeConfig {
  std::string service_id = "connector_default";
  std::string listen_host = "127.0.0.1";
  int listen_port = 18300;
  int listen_proxy_port = 18301;
  std::string db_path;              // empty => persistence disabled
  int status_history_limit = 5000;  // cap for connector_node_status per node
};


class ConnectorProxyServer {
public:
  explicit ConnectorProxyServer(ConnectorRuntimeConfig config);

  int Run();
  void Pull();

  void RequestStop();

  void HandleStatusUpdate(const std::string& node_name,
                          const std::shared_ptr<ConnectorSession> &session,
                          float load_status,
                          int ping_ms,
                          nlohmann::json payload);

  bool HasMetrics(const std::string& node_name);

  bool PairEstablished(const std::string& node_name,
                       const std::string &pair_node_name) const;

private:
  void HandleMessage(const nlohmann::json& payload, std::weak_ptr<Session> sender);
  void HandleError(const boost::system::error_code &ec, std::weak_ptr<Session> sender);

  void doAccept();

  void SendStatus(const std::string &node_name) const;

  // Persistence hooks (no-ops when the store is disabled).
  void PersistNewPairs(const std::vector<std::pair<std::string, std::string>>& pairs);
  void PersistNodeStatus(const std::string& node_name, int ping_ms,
                         float load_status, const nlohmann::json& payload);

  naim::connector_server::Connector connector_;
  ConnectorRuntimeConfig config_;
  std::unique_ptr<ConnectorStore> store_;

  // Boost Asio core objects
  boost::asio::io_context io_context_;
  std::unique_ptr<boost::asio::ip::tcp::acceptor> acceptor_;
  std::atomic<bool> stop_requested_{false};
  std::unordered_map<std::string, std::weak_ptr<ConnectorSession>> sessions_;
  std::unordered_set<std::shared_ptr<ConnectorSession>> active_sessions;
};
}
}