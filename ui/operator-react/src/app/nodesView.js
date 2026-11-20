import { runtimeIndicatorClass } from "./planeView.js";

export function hostObservationStatusClass(status) {
  const normalized = String(status || "").toLowerCase();
  if (normalized === "failed" || normalized === "error") {
    return "is-critical";
  }
  if (normalized === "stale" || normalized === "degraded") {
    return "is-warning";
  }
  if (normalized === "ok" || normalized === "healthy" || normalized === "ready") {
    return "is-healthy";
  }
  return "is-booting";
}

export function nodeStatusLabel(runtimeLaunchReady, runtimePhase, health) {
  if (runtimeLaunchReady) {
    return "ready";
  }
  if (runtimePhase === "starting" || runtimePhase === "stopping" || runtimePhase === "pending") {
    return runtimePhase;
  }
  return health || "unknown";
}

export function nodeConnectivityStatus(host) {
  const registry = host?.registry || host || {};
  const runtimeStatus = host?.runtime_status || null;
  const runtimeAvailable = runtimeStatus?.available === true;
  const runtimePhase = runtimeStatus?.phase || "";
  const health = String(host?.status || "").toLowerCase();
  const sessionState = String(registry?.session_state || "").toLowerCase();
  const registrationState = String(registry?.registration_state || "").toLowerCase();
  const onboardingState = String(registry?.onboarding_state || "").toLowerCase();

  if (runtimeAvailable) {
    return { indicatorClass: "is-healthy", label: "ready" };
  }
  if (runtimePhase === "starting" || runtimePhase === "stopping" || runtimePhase === "pending") {
    return {
      indicatorClass: runtimeIndicatorClass(false, health),
      label: runtimePhase,
    };
  }
  if (health === "stale" || health === "failed" || health === "error") {
    return { indicatorClass: "is-critical", label: health };
  }
  if (sessionState === "connected") {
    return { indicatorClass: "is-healthy", label: "connected" };
  }
  if (sessionState === "disconnected") {
    return { indicatorClass: "is-warning", label: "disconnected" };
  }
  if (onboardingState === "pending" || registrationState === "provisioned") {
    return { indicatorClass: "is-booting", label: "onboarding" };
  }
  return {
    indicatorClass: hostObservationStatusClass(health),
    label: health || sessionState || registrationState || "unknown",
  };
}

export function peerLinkState(link) {
  if (String(link?.state || "").trim()) {
    return String(link.state).toLowerCase();
  }
  if (link?.tcp_reachable === true) {
    return "direct";
  }
  if (link?.seen_udp === true) {
    return "partial";
  }
  return "stale";
}

export function hostRegistryNodeName(host) {
  return String(host?.node_name || host?.nodeName || host?.name || "").trim();
}

export function registeredHostNodeNames(hosts) {
  return new Set(
    (Array.isArray(hosts) ? hosts : [])
      .map((host) => hostRegistryNodeName(host))
      .filter(Boolean),
  );
}

export function summarizePeerLinks(items) {
  return (Array.isArray(items) ? items : []).reduce(
    (current, item) => {
      const state = peerLinkState(item);
      return {
        ...current,
        total: current.total + 1,
        direct: current.direct + (state === "direct" ? 1 : 0),
        partial: current.partial + (state === "partial" ? 1 : 0),
        stale: current.stale + (state === "stale" ? 1 : 0),
      };
    },
    { total: 0, direct: 0, partial: 0, stale: 0 },
  );
}

export function splitPeerLinksByRegisteredHosts(items, hosts) {
  const registeredNames = registeredHostNodeNames(hosts);
  if (registeredNames.size === 0) {
    return {
      registered: Array.isArray(items) ? items : [],
      unregistered: [],
    };
  }
  return (Array.isArray(items) ? items : []).reduce(
    (current, item) => {
      const observerNodeName = String(item?.observer_node_name || "").trim();
      const peerNodeName = String(item?.peer_node_name || "").trim();
      const registered =
        registeredNames.has(observerNodeName) && registeredNames.has(peerNodeName);
      current[registered ? "registered" : "unregistered"].push(item);
      return current;
    },
    { registered: [], unregistered: [] },
  );
}

export function registeredLanPeers(registry, hosts) {
  const peers = Array.isArray(registry?.lan_peers) ? registry.lan_peers : [];
  const registeredNames = registeredHostNodeNames(hosts);
  if (registeredNames.size === 0) {
    return peers;
  }
  return peers.filter((peer) => registeredNames.has(String(peer?.peer_node_name || "").trim()));
}

export function uniquePeerLinks(items) {
  const seen = new Set();
  const result = [];
  for (const item of Array.isArray(items) ? items : []) {
    const key = [
      item?.observer_node_name || "",
      item?.peer_node_name || "",
      item?.peer_endpoint || "",
    ].join("\u0000");
    if (seen.has(key)) {
      continue;
    }
    seen.add(key);
    result.push(item);
  }
  return result;
}

export function buildPeerLinksFromHostRegistry(hosts) {
  const items = [];
  for (const host of Array.isArray(hosts) ? hosts : []) {
    const observerNodeName = hostRegistryNodeName(host);
    if (!observerNodeName || !Array.isArray(host?.lan_peers)) {
      continue;
    }
    for (const peer of host.lan_peers) {
      const state = peerLinkState(peer);
      items.push({
        ...peer,
        observer_node_name: peer?.observer_node_name || observerNodeName,
        peer_node_name: peer?.peer_node_name || "",
        same_lan: peer?.same_lan === true || state === "direct",
        state,
      });
    }
  }
  const summary = summarizePeerLinks(items);
  return { items, summary };
}
