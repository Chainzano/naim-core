#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The direct links between nodes in one LAN, from the reports of the nodes.
class NodePeerLinks final {
 public:
  explicit NodePeerLinks(naim::ControllerStore& store);

  // Stores the peers that the node sees.
  void Record(const naim::HostObservation& observation) const;
  // The links of one node or of all nodes. Removes the links that are too old.
  nlohmann::json BuildPayload(const std::optional<std::string>& node_name) const;
  // The LAN address of `peer` when both nodes see a direct link.
  std::optional<std::string> DirectEndpoint(const std::string& node_name,
                                            const std::string& peer) const;

 private:
  using Link = naim::HostPeerLinkRecord;

  // "direct", "partial" or "stale".
  static std::string State(const Link& link, const std::optional<Link>& reverse);
  static bool IsFresh(const Link& link);
  static nlohmann::json LinkPayload(const Link& link, const std::string& state);

  naim::ControllerStore& store_;
};

}  // namespace naim::controller
