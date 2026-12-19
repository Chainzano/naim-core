#include "naim/control/plane/plane_instance_target.h"

#include <algorithm>
#include <string>

#include "naim/control/host/runtime_proxy_queue.h"
#include "naim/control/infra/controller_local_node.h"

namespace naim::controller {

std::optional<ControllerEndpointTarget> PlaneInstanceTarget::Of(const InstanceSpec& instance) {
  const auto port = std::ranges::find_if(
      instance.published_ports, [](const PublishedPort& item) { return item.host_port > 0; });
  if (port == instance.published_ports.end()) {
    return std::nullopt;
  }
  ControllerEndpointTarget target;
  target.host = port->host_ip.empty() || port->host_ip == "0.0.0.0" ? "127.0.0.1" : port->host_ip;
  target.port = port->host_port;
  target.raw = "http://" + target.host + ":" + std::to_string(target.port);
  target.node_name = instance.node_name;
  if (!IsControllerLocalNodeName(target.node_name) && RuntimeProxyQueue::IsNodeLocal(target.host)) {
    target.route_via_hostd_proxy = true;
    target.route_mode = "hostd-runtime-proxy";
  }
  return target;
}

}  // namespace naim::controller
