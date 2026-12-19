#include "naim/control/host/node_peer_links.h"

#include <map>
#include <utility>

#include "naim/control/infra/controller_time_support.h"
#include "naim/control/infra/nullable_json.h"
#include "naim/runtime/runtime_status.h"

namespace naim::controller {

using nlohmann::json;

namespace {

constexpr int kFreshSeconds = 120;

}  // namespace

NodePeerLinks::NodePeerLinks(naim::ControllerStore& store) : store_(store) {}

void NodePeerLinks::Record(const naim::HostObservation& observation) const {
  if (observation.network_telemetry_json.empty()) {
    return;
  }
  const auto parsed = json::parse(observation.network_telemetry_json, nullptr, false);
  if (!parsed.is_object()) {
    return;
  }
  const auto network =
      naim::DeserializeNetworkTelemetryJson(observation.network_telemetry_json);
  for (const auto& peer : network.peer_discovery) {
    if (peer.peer_node_name.empty() || peer.peer_node_name == observation.node_name) {
      continue;
    }
    Link link;
    link.observer_node_name = observation.node_name;
    link.peer_node_name = peer.peer_node_name;
    link.peer_endpoint = peer.peer_endpoint;
    link.local_interface = peer.local_interface;
    link.remote_address = peer.remote_address;
    link.seen_udp = peer.seen_udp;
    link.tcp_reachable = peer.tcp_reachable;
    link.rtt_ms = peer.rtt_ms;
    link.last_seen_at = peer.last_seen_at.empty() ? observation.heartbeat_at : peer.last_seen_at;
    link.last_probe_at =
        peer.last_probe_at.empty() ? observation.heartbeat_at : peer.last_probe_at;
    store_.UpsertHostPeerLink(link);
  }
}

json NodePeerLinks::BuildPayload(const std::optional<std::string>& node_name) const {
  store_.DeleteStaleHostPeerLinks(ControllerTimeSupport::SqlTimestampAfterSeconds(-kFreshSeconds));
  const auto links = store_.LoadHostPeerLinks(node_name, std::nullopt);
  std::map<std::pair<std::string, std::string>, Link> by_direction;
  for (const auto& link : links) {
    by_direction[{link.observer_node_name, link.peer_node_name}] = link;
  }
  json items = json::array();
  std::map<std::string, int> counts;
  for (const auto& link : links) {
    const auto reverse = by_direction.find({link.peer_node_name, link.observer_node_name});
    const auto state = State(link, reverse == by_direction.end()
                                       ? std::nullopt
                                       : std::optional<Link>(reverse->second));
    ++counts[state];
    items.push_back(LinkPayload(link, state));
  }
  return json{{"service", "naim-controller"},
              {"node_name", node_name.has_value() ? json(*node_name) : json(nullptr)},
              {"items", std::move(items)},
              {"summary", json{{"total", links.size()},
                               {"direct", counts["direct"]},
                               {"partial", counts["partial"]},
                               {"stale", counts["stale"]}}}};
}

std::optional<std::string> NodePeerLinks::DirectEndpoint(const std::string& node_name,
                                                         const std::string& peer) const {
  const auto forward = store_.LoadHostPeerLinks(node_name, peer);
  const auto reverse = store_.LoadHostPeerLinks(peer, node_name);
  if (forward.empty() ||
      State(forward.front(), reverse.empty() ? std::nullopt
                                             : std::optional<Link>(reverse.front())) != "direct") {
    return std::nullopt;
  }
  return forward.front().peer_endpoint;
}

std::string NodePeerLinks::State(const Link& link, const std::optional<Link>& reverse) {
  if (!IsFresh(link)) {
    return "stale";
  }
  const bool direct = reverse.has_value() && IsFresh(*reverse) && link.tcp_reachable &&
                      reverse->tcp_reachable;
  return direct ? "direct" : "partial";
}

bool NodePeerLinks::IsFresh(const Link& link) {
  const auto fresh = [](const std::string& timestamp) {
    const auto age = timestamp.empty() ? std::nullopt
                                       : ControllerTimeSupport::TimestampAgeSeconds(timestamp);
    return age.has_value() && *age >= 0 && *age <= kFreshSeconds;
  };
  return fresh(link.last_probe_at) || fresh(link.last_seen_at);
}

json NodePeerLinks::LinkPayload(const Link& link, const std::string& state) {
  return json{
      {"observer_node_name", link.observer_node_name},
      {"peer_node_name", link.peer_node_name},
      {"peer_endpoint", NullableJson::Text(link.peer_endpoint)},
      {"local_interface", NullableJson::Text(link.local_interface)},
      {"remote_address", NullableJson::Text(link.remote_address)},
      {"seen_udp", link.seen_udp},
      {"tcp_reachable", link.tcp_reachable},
      {"same_lan", state == "direct"},
      {"state", state},
      {"rtt_ms", link.rtt_ms > 0 ? json(link.rtt_ms) : json(nullptr)},
      {"last_seen_at", NullableJson::Text(link.last_seen_at)},
      {"last_probe_at", NullableJson::Text(link.last_probe_at)},
      {"updated_at", NullableJson::Text(link.updated_at)},
  };
}

}  // namespace naim::controller
