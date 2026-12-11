#pragma once

#include <optional>
#include <string>

#include "naim/state/models.h"

namespace naim {

// The outbound broker service of a plane (runtime/egress). The webgateway
// accepts only http://outbound-broker:18160 as its egress URL, so the broker
// is the path of the plane to public web hosts. The service runs on the node
// of the webgateway as user 18160, with a read-only root, without
// capabilities and without the controller host. It mounts the issuer
// registry read-only and its own state folder; both are host folders that
// scripts/configure-outbound-issuer.py makes for the plane.
class OutboundBrokerComposeService {
 public:
  static constexpr const char* kNetworkAlias = "outbound-broker";
  static constexpr const char* kHostRoot = "/var/lib/naim/egress";
  static constexpr int kPort = 18160;
  static constexpr int kMemoryLimitMb = 1024;

  explicit OutboundBrokerComposeService(const DesiredState& state);

  // The broker service of this node, or nothing when the plane has no
  // broker or its webgateway runs on another node.
  std::optional<ComposeService> BuildForNode(const std::string& node_name) const;

 private:
  const DesiredState& state_;
};

}  // namespace naim
