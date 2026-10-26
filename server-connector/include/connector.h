#pragma once

#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace naim::connector_server {

class ConnectorProxyServer;

struct NodeLocation {
  std::string node_id;
  std::string acces_token;
  int ping = 0;
  float total_load = 0;

  int rating() const;
};

/**
 * @brief The ConnectorApp class contains simple data table with connection information.
 */
class Connector {

public:
  Connector(const ConnectorProxyServer* server);

  bool AddNode(const NodeLocation& node);
  void UpdateNode(const NodeLocation& node);
  bool RemoveNode(const NodeLocation& node);
  // Returns the pairs newly established by this pass so the caller (the proxy)
  // can persist them; the in-memory notification push still happens internally.
  std::vector<std::pair<std::string, std::string>> RecalculatePairs();
  std::string GetPair(const std::string& node_name);
  bool HasPair(const std::string& node_name) const;

  bool HasMetrics(const std::string& node_name) const;

private:


  std::unordered_map<std::string, NodeLocation> known_nodes_;
  std::vector<std::string> free_nodes_;
  std::vector<std::string> overload_nodes_;

  std::unordered_map<std::string, std::string> node_pairs_;
  std::unordered_map<std::string, std::string> used_nodes_;

  const ConnectorProxyServer* server_ = nullptr;
  mutable std::mutex mutex_;
  mutable std::mutex mutexPairs_;

  // here is map of all connected nodes
};

}