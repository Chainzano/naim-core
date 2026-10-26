#include <connector.h>
#include <algorithm>
#include <connector_proxy_server.h>

namespace naim {
namespace connector_server {

Connector::Connector(const ConnectorProxyServer *server) : server_(server) {}

bool Connector::HasPair(const std::string &node_name) const {
  std::lock_guard lock(mutexPairs_);
  // Bidirectional, like GetPair: the overload side lives in node_pairs_, the
  // free side in used_nodes_. Both sides must report "has a pair", so both
  // controllers learn the pairing from the proxystatus push (the free node
  // would otherwise stay unaware of it).
  return node_pairs_.contains(node_name) || used_nodes_.contains(node_name);
}

void Connector::UpdateNode(const NodeLocation &node) {
  std::lock_guard lock(mutex_);

  {
    std::lock_guard lockPairs(mutexPairs_);
    if (node_pairs_.contains(node.node_id) || used_nodes_.contains(node.node_id)) {
      // Note: Skip updating metrics for currently paired nodes
      return;
    }
  }

  bool sortRequired = false;

  if (known_nodes_.contains(node.node_id)) {
    auto &dataRef = known_nodes_[node.node_id];
    float oldLoad = dataRef.total_load;
    int oldPing = dataRef.ping;

    dataRef = node;
    sortRequired = (oldLoad != node.total_load) || (oldPing != node.ping);

    bool wasActive = oldPing > 0;
    bool isActive = node.ping > 0;

    if (!wasActive && isActive) {
      // First metric update with positive ping
      if (node.total_load <= 0.5f) {
        free_nodes_.push_back(node.node_id);
      } else {
        overload_nodes_.push_back(node.node_id);
      }
      sortRequired = true;
    } else if (wasActive && isActive) {
      // Transition between free and overloaded states
      bool wasOverloaded = oldLoad > 0.5f;
      bool isOverloaded = node.total_load > 0.5f;

      if (!wasOverloaded && isOverloaded) {
        std::erase(free_nodes_, node.node_id);
        overload_nodes_.push_back(node.node_id);
        sortRequired = true;
      } else if (wasOverloaded && !isOverloaded) {
        std::erase(overload_nodes_, node.node_id);
        free_nodes_.push_back(node.node_id);
        sortRequired = true;
      }
    }
  } else {
    known_nodes_[node.node_id] = node;

    if (node.ping > 0) {
      if (node.total_load <= 0.5f) {
        free_nodes_.push_back(node.node_id);
      } else {
        overload_nodes_.push_back(node.node_id);
      }
      sortRequired = true;
    }
  }

  if (sortRequired) {
    auto comparator = [this](const std::string &a, const std::string &b) {
      auto itA = known_nodes_.find(a);
      auto itB = known_nodes_.find(b);
      if (itA == known_nodes_.end() || itB == known_nodes_.end()) {
        return false;
      }
      return itA->second.rating() < itB->second.rating();
    };

    std::sort(free_nodes_.begin(), free_nodes_.end(), comparator);
    std::sort(overload_nodes_.begin(), overload_nodes_.end(), comparator);
  }
}

bool Connector::RemoveNode(const NodeLocation &node) {
  std::lock_guard lock(mutex_);
  std::lock_guard lockPairs(mutexPairs_);

  if (known_nodes_.erase(node.node_id)) {
    std::erase(free_nodes_, node.node_id);
    std::erase(overload_nodes_, node.node_id);

    // Clean up paired records if present, and return the surviving partner to
    // the availability lists: paired nodes are removed from free_nodes_ /
    // overload_nodes_ when the pair forms and are never re-added by
    // UpdateNode (same metrics -> no transition). Without this restoration the
    // partner stays invisible to RecalculatePairs and can never be re-paired
    // while the proxy is alive (only a proxy restart would recover it).
    std::string partner;
    if (auto it = node_pairs_.find(node.node_id); it != node_pairs_.end()) {
      partner = it->second;
      used_nodes_.erase(partner);
      node_pairs_.erase(it);
    } else if (auto it = used_nodes_.find(node.node_id); it != used_nodes_.end()) {
      partner = it->second;
      node_pairs_.erase(partner);
      used_nodes_.erase(it);
    }
    if (!partner.empty() && known_nodes_.contains(partner)) {
      const auto &partner_data = known_nodes_.at(partner);
      if (partner_data.ping > 0) {
        if (partner_data.total_load <= 0.5f) {
          free_nodes_.push_back(partner);
        } else {
          overload_nodes_.push_back(partner);
        }
      }
    }

    return true;
  }

  return false;
}

std::vector<std::pair<std::string, std::string>> Connector::RecalculatePairs() {
  std::vector<std::pair<std::string, std::string>> established_pairs;

  {
    std::lock_guard lock(mutex_);
    std::lock_guard lockPairs(mutexPairs_);

    auto overloadIt = overload_nodes_.begin();
    while (overloadIt != overload_nodes_.end()) {
      const std::string &overload_name = *overloadIt;

      auto knownIt = known_nodes_.find(overload_name);
      if (knownIt == known_nodes_.end() || knownIt->second.ping <= 0 || node_pairs_.contains(overload_name)) {
        ++overloadIt;
        continue;
      }

      auto freeIt = std::find_if(free_nodes_.begin(), free_nodes_.end(), [&](const std::string &free_name) {
        return free_name != overload_name &&
               !node_pairs_.contains(free_name) &&
               !used_nodes_.contains(free_name) &&
               known_nodes_.contains(free_name);
      });

      if (freeIt != free_nodes_.end()) {
        const std::string free_name = *freeIt;

        node_pairs_[overload_name] = free_name;
        used_nodes_[free_name] = overload_name;
        established_pairs.emplace_back(overload_name, free_name);

        // Instantly remove paired nodes from available search lists
        free_nodes_.erase(freeIt);
        overloadIt = overload_nodes_.erase(overloadIt);
      } else {
        // No available pair found for current overloaded node
        break;
      }
    }
  }

  // Notify server outside of mutex locks
  if (server_) {
    for (const auto &[overload_node, free_node] : established_pairs) {
      server_->PairEstablished(overload_node, free_node);
    }
  }
  return established_pairs;
}

std::string Connector::GetPair(const std::string &node_name) {
  std::lock_guard lock(mutexPairs_);

  // Bidirectional: node_pairs_ maps overload->free, used_nodes_ maps free->overload.
  // A node may send traffic as either side of the pair, so resolve whichever map
  // contains it; otherwise there is no connected peer.
  auto it = node_pairs_.find(node_name);
  if (it != node_pairs_.end()) {
    return it->second;
  }
  auto rev = used_nodes_.find(node_name);
  if (rev != used_nodes_.end()) {
    return rev->second;
  }
  return std::string{};
}

bool Connector::HasMetrics(const std::string &node_name) const {
  std::lock_guard lock(mutex_);

  auto it = known_nodes_.find(node_name);
  return (it != known_nodes_.end()) ? it->second.ping > 0 : false;
}

int NodeLocation::rating() const {
  return static_cast<int>((ping + 1) * (total_load + 0.01f) * 1000);
}

} // namespace connector_server
} // namespace naim