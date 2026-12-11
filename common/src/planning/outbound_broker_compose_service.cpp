#include "naim/planning/outbound_broker_compose_service.h"

#include <algorithm>
#include <stdexcept>

namespace naim {

OutboundBrokerComposeService::OutboundBrokerComposeService(const DesiredState& state)
    : state_(state) {}

std::optional<ComposeService> OutboundBrokerComposeService::BuildForNode(
    const std::string& node_name) const {
  if (!state_.browsing.has_value() || !state_.browsing->enabled ||
      !state_.browsing->outbound_broker.enabled) {
    return std::nullopt;
  }
  const auto webgateway = std::find_if(
      state_.instances.begin(), state_.instances.end(),
      [](const InstanceSpec& instance) { return instance.role == InstanceRole::Browsing; });
  if (webgateway == state_.instances.end() || webgateway->node_name != node_name) {
    return std::nullopt;
  }
  ComposeService service;
  service.name = std::string(kNetworkAlias) + "-" + state_.plane_name;
  if (std::any_of(state_.instances.begin(), state_.instances.end(),
                  [&](const InstanceSpec& instance) { return instance.name == service.name; })) {
    throw std::runtime_error("The outbound broker service name conflicts with an instance");
  }
  const std::string port = std::to_string(kPort);
  service.image = state_.browsing->outbound_broker.image;
  // The image entrypoint is runtime/egress/server.py; these are its arguments.
  service.command = "--listen 0.0.0.0 --port " + port +
                    " --issuers /naim/egress/issuers/issuers.json"
                    " --state-root /naim/egress/state";
  service.memory_limit_mb = kMemoryLimitMb;
  service.labels = {
      {"naim.plane", state_.plane_name},
      {"naim.role", "outbound-broker"},
      {"naim.node", node_name},
  };
  service.network_aliases = {kNetworkAlias};
  service.user = "18160:18160";
  service.read_only_root = true;
  service.tmpfs = {"/tmp:rw,nosuid,nodev"};
  service.cap_drop = {"ALL"};
  service.security_opts = {"no-new-privileges:true", "apparmor=naim-container-runtime"};
  const std::string host_root = kHostRoot;
  service.volumes = {
      {host_root + "/issuers/" + state_.plane_name, "/naim/egress/issuers", true},
      {host_root + "/state/" + state_.plane_name, "/naim/egress/state", false},
  };
  // The image has no curl; the health route needs no release.
  service.healthcheck =
      "CMD-SHELL python3 -c \"import urllib.request; "
      "urllib.request.urlopen('http://127.0.0.1:" + port + "/health', timeout=3)\"";
  return service;
}

}  // namespace naim
