import { createPortal } from "react-dom";
import { compactBytes, formatDashboardMegabytesMbGb, formatMilliseconds, formatTemperature, formatTimestamp, yesNo } from "../app/format.js";
import { nodeConnectivityStatus, registeredLanPeers } from "../app/nodesView.js";
import { useOperator } from "../app/OperatorContext.jsx";
import { statusDot } from "./common.jsx";
import { NodeAccessActions } from "./NodeAccessActions.jsx";

export function NodeRoleBadges({ host }) {
  const {
    nodeRoleLabels,
    rolePillClass,
  } = useOperator();
  return (
    <div className="role-badges">
      {nodeRoleLabels(host).map((role) => (
        <span className={`tag ${rolePillClass(role)}`} key={`${host?.node_name}:${role}`}>
          {role}
        </span>
      ))}
    </div>
  );
}

export function HostServiceControls({ host }) {
  const {
    actionBusy,
    authState,
    isAutoStorageRole,
    isKnowledgeVaultSelectedForHost,
    isKnowledgeVaultServiceActive,
    isManualStorageRole,
    isStorageRoleEligible,
    isStorageRoleSelected,
    knowledgeVaultServiceLabel,
    knowledgeVaultStatus,
    setHostKnowledgeVault,
    setHostStorageRole,
  } = useOperator();
  const registry = host?.registry || host || {};
  if (!registry?.node_name) {
    return null;
  }
  const nodeName = registry.node_name;
  const autoStorage = isAutoStorageRole(host);
  const manualStorage = isManualStorageRole(host);
  const storageSelected = isStorageRoleSelected(host);
  const storageEligible = isStorageRoleEligible(host);
  const storageBusy = actionBusy === `storage-role:${nodeName}`;
  const knowledgeBusy = actionBusy === `knowledge-vault:${nodeName}`;
  const canManageRoles = authState.user?.role === "admin";
  const knowledgeSelected = isKnowledgeVaultSelectedForHost(host);
  const knowledgeOwnedByOtherNode =
    isKnowledgeVaultServiceActive() &&
    knowledgeVaultStatus?.node_name &&
    knowledgeVaultStatus.node_name !== nodeName;
  const storageDetail = autoStorage
    ? "auto-assigned"
    : manualStorage
      ? "manual override"
      : storageEligible
        ? "eligible"
        : "not eligible";
  const storageDisabled =
    autoStorage ||
    storageBusy ||
    !canManageRoles ||
    (!manualStorage && !storageEligible);
  const knowledgeDisabled =
    knowledgeBusy ||
    !canManageRoles ||
    !storageSelected ||
    knowledgeOwnedByOtherNode;

  return (
    <div className="node-service-controls">
      <label
        className={`node-service-checkbox ${storageSelected ? "is-active" : ""}`}
        title={
          autoStorage
            ? "Storage role is derived automatically from node inventory"
            : !canManageRoles
              ? "Admin role required"
              : storageEligible
                ? "Select this node for storage-capable services"
                : "This node is not eligible for the storage role"
        }
      >
        <input
          type="checkbox"
          checked={storageSelected}
          disabled={storageDisabled}
          onChange={(event) => setHostStorageRole(registry, event.target.checked)}
        />
        <span>
          <strong>Storage</strong>
          <small>{storageBusy ? "updating" : storageDetail}</small>
        </span>
      </label>
      <label
        className={`node-service-checkbox ${knowledgeSelected ? "is-active" : ""}`}
        title={
          !canManageRoles
            ? "Admin role required"
            : !storageSelected
              ? "Requires selected or auto-assigned storage role"
              : knowledgeOwnedByOtherNode
                ? "Knowledge Vault is assigned to another node"
                : "Run canonical Knowledge Vault as a separate service container on this storage node"
        }
      >
        <input
          type="checkbox"
          checked={knowledgeSelected}
          disabled={knowledgeDisabled}
          onChange={(event) => setHostKnowledgeVault(registry, event.target.checked)}
        />
        <span>
          <strong>Knowledge Vault</strong>
          <small>{knowledgeBusy ? "updating" : knowledgeVaultServiceLabel(host)}</small>
        </span>
      </label>
    </div>
  );
}

export function HostCards({ items }) {
  const {
    hostdHosts,
    openHostOverview,
  } = useOperator();
  return (
    <div className="plane-list">
      {items.map((host) => {
        const cpu = host?.cpu_telemetry?.summary || {};
        const gpu = host?.gpu_telemetry?.summary || {};
        const connectivity = nodeConnectivityStatus(host);
        const registry = host?.registry || null;
        const storageCapacity = registry?.capacity_summary || {};
        const usedMemoryBytes = Number(cpu.used_memory_bytes || 0);
        const totalMemoryBytes = Number(cpu.total_memory_bytes || storageCapacity.total_memory_bytes || 0);
        const gpuDeviceCount = Number(gpu.device_count || storageCapacity.gpu_count || 0);
        const lanPeers = registeredLanPeers(registry, hostdHosts);
        const directLanPeers = lanPeers.filter((peer) => peer?.tcp_reachable === true);
        const storageTotalBytes = Number(storageCapacity.storage_total_bytes || 0);
        const storageFreeBytes = Number(storageCapacity.storage_free_bytes || 0);
        return (
          <article className="node-card" key={host?.node_name || host?.observed_at}>
            <button
              className="node-card-main"
              type="button"
              onClick={() => openHostOverview(host?.node_name)}
              aria-label={`open node overview for ${host?.node_name || "unknown host"}`}
            >
              <div className="card-row">
                <strong>{host?.node_name || "unknown-host"}</strong>
                <div className={`pill ${connectivity.indicatorClass}`}>
                  {statusDot(connectivity.indicatorClass)}
                  <span>{connectivity.label}</span>
                </div>
              </div>
              {<NodeRoleBadges host={host} />}
            </button>
            <div className="metric-grid">
              <div className="metric-row"><span>GPU count</span><strong>{gpuDeviceCount || "n/a"}</strong></div>
              <div className="metric-row"><span>Memory</span><strong>{totalMemoryBytes > 0 ? `${compactBytes(usedMemoryBytes)} / ${compactBytes(totalMemoryBytes)}` : "n/a"}</strong></div>
              <div className="metric-row"><span>Storage</span><strong>{storageTotalBytes > 0 ? `${compactBytes(storageFreeBytes)} free` : "n/a"}</strong></div>
              <div className="metric-row"><span>LAN peers</span><strong>{lanPeers.length > 0 ? `${directLanPeers.length}/${lanPeers.length} direct` : "n/a"}</strong></div>
              <div className="metric-row"><span>Heartbeat</span><strong>{formatTimestamp(host?.observed_at || host?.heartbeat_at)}</strong></div>
            </div>
            {registry ? <HostServiceControls host={host} /> : null}
          </article>
        );
      })}
    </div>
  );
}

export function HostOverviewModal({ host }) {
  const {
    closeHostOverview,
    hostdHosts,
    isStorageRoleEligible,
    isStorageRoleSelected,
    knowledgeVaultServiceLabel,
  } = useOperator();
  if (!host) {
    return null;
  }
  const registry = host?.registry || host || {};
  const cpu = host?.cpu_telemetry?.summary || {};
  const gpu = host?.gpu_telemetry?.summary || {};
  const capacity = registry?.capacity_summary || {};
  const connectivity = nodeConnectivityStatus(host);
  const runtimeStatus = host?.runtime_status || {};
  const runtimeAvailable = runtimeStatus?.available === true;
  const runtimePhase =
    runtimeStatus?.phase ||
    runtimeStatus?.runtime?.runtime_phase ||
    (runtimeAvailable ? "ready" : "unavailable");
  const storageSelected = isStorageRoleSelected(host);
  const storageEligible = isStorageRoleEligible(host);
  const lanPeers = registeredLanPeers(registry, hostdHosts);
  const unregisteredLanPeers = Array.isArray(registry?.unregistered_lan_peers)
    ? registry.unregistered_lan_peers
    : [];
  const gpuDeviceCount = Number(gpu.device_count || capacity.gpu_count || 0);
  const totalMemoryBytes = Number(cpu.total_memory_bytes || capacity.total_memory_bytes || 0);
  const usedMemoryBytes = Number(cpu.used_memory_bytes || 0);
  const storageTotalBytes = Number(capacity.storage_total_bytes || 0);
  const storageFreeBytes = Number(capacity.storage_free_bytes || 0);
  const showStorageDetails = storageSelected || storageEligible || storageTotalBytes > 0;
  const transportCapabilities = registry?.transport_capabilities || {};
  const supportedControlTransports = Array.isArray(
    transportCapabilities.supported_control_transports,
  )
    ? transportCapabilities.supported_control_transports.join(", ")
    : "http-long-poll";

  // A portal keeps the dialog above the page header: a .panel parent is its own stacking context.
  return createPortal(
    <div className="modal-backdrop" role="presentation" onClick={closeHostOverview}>
      <section
        className="modal-card node-overview-modal"
        role="dialog"
        aria-modal="true"
        aria-label={`node overview ${host?.node_name || "unknown-host"}`}
        onClick={(event) => event.stopPropagation()}
      >
        <div className="card-row">
          <div>
            <h2>{host?.node_name || "unknown-host"}</h2>
            {<NodeRoleBadges host={host} />}
          </div>
          <div className={`pill ${connectivity.indicatorClass}`}>
            {statusDot(connectivity.indicatorClass)}
            <span>{connectivity.label}</span>
          </div>
        </div>
        <div className="metric-grid">
          <div className="metric-row"><span>Registration</span><strong>{registry?.registration_state || "n/a"}</strong></div>
          <div className="metric-row"><span>Session</span><strong>{registry?.session_state || "n/a"}</strong></div>
          <div className="metric-row"><span>Runtime</span><strong>{runtimePhase}</strong></div>
          <div className="metric-row"><span>Launch ready</span><strong>{yesNo(runtimeAvailable)}</strong></div>
          <div className="metric-row"><span>Derived role</span><strong>{registry?.derived_role || "n/a"}</strong></div>
          <div className="metric-row"><span>Role reason</span><strong>{registry?.role_reason || "n/a"}</strong></div>
          <div className="metric-row"><span>Execution</span><strong>{registry?.execution_mode || "n/a"}</strong></div>
          <div className="metric-row"><span>Transport</span><strong>{registry?.transport_mode || "n/a"}</strong></div>
          <div className="metric-row"><span>Control</span><strong>{transportCapabilities.preferred_control_transport || "http-long-poll"}</strong></div>
          <div className="metric-row"><span>Supported control</span><strong>{supportedControlTransports}</strong></div>
          <div className="metric-row"><span>Resumable bulk</span><strong>{yesNo(transportCapabilities.supports_resumable_transfer)}</strong></div>
          <div className="metric-row"><span>Advertised</span><strong>{registry?.advertised_address || "n/a"}</strong></div>
          <div className="metric-row"><span>Link address</span><strong>{registry?.link_address || "n/a"}</strong></div>
          <div className="metric-row"><span>Heartbeat</span><strong>{formatTimestamp(host?.observed_at || host?.heartbeat_at || registry?.last_heartbeat_at)}</strong></div>
        </div>
        <section className="subpanel">
          <div className="subpanel-header">
            <h3>Capacity</h3>
            <span className="subpanel-meta">Host inventory and live telemetry for this node.</span>
          </div>
          <div className="metric-grid">
            <div className="metric-row"><span>GPU count</span><strong>{gpuDeviceCount || "n/a"}</strong></div>
            {gpuDeviceCount > 0 ? (
              <>
                <div className="metric-row"><span>GPU temp</span><strong>{Number(gpu.temperature_device_count || 0) > 0 ? formatTemperature(gpu.hottest_temperature_c) : "n/a"}</strong></div>
                <div className="metric-row"><span>GPU VRAM</span><strong>{Number(gpu.total_vram_mb || 0) > 0 ? `${formatDashboardMegabytesMbGb(gpu.used_vram_mb)} / ${formatDashboardMegabytesMbGb(gpu.total_vram_mb)}` : "n/a"}</strong></div>
              </>
            ) : null}
            <div className="metric-row"><span>Memory</span><strong>{totalMemoryBytes > 0 ? `${compactBytes(usedMemoryBytes)} / ${compactBytes(totalMemoryBytes)}` : "n/a"}</strong></div>
            <div className="metric-row"><span>CPU temp</span><strong>{cpu.temperature_available ? formatTemperature(cpu.max_temperature_c ?? cpu.temperature_c) : "n/a"}</strong></div>
            {showStorageDetails ? (
              <>
                <div className="metric-row"><span>Storage role</span><strong>{storageSelected ? "selected" : storageEligible ? "available" : "not eligible"}</strong></div>
                <div className="metric-row"><span>Storage root</span><strong>{capacity.storage_root || "n/a"}</strong></div>
                <div className="metric-row"><span>Storage total</span><strong>{storageTotalBytes > 0 ? compactBytes(storageTotalBytes) : "n/a"}</strong></div>
                <div className="metric-row"><span>Storage free</span><strong>{storageFreeBytes > 0 ? compactBytes(storageFreeBytes) : "n/a"}</strong></div>
                <div className="metric-row"><span>Knowledge Vault</span><strong>{knowledgeVaultServiceLabel(host)}</strong></div>
              </>
            ) : null}
          </div>
        </section>
        <section className="subpanel">
          <div className="subpanel-header">
            <h3>Telemetry pipeline</h3>
            <span className="subpanel-meta">Collector, bus, publisher, and controller timing.</span>
          </div>
          <div className="metric-grid">
            <div className="metric-row"><span>Schema</span><strong>{host?.telemetry_schema_version || "n/a"}</strong></div>
            <div className="metric-row"><span>Source</span><strong>{host?.telemetry_source || "n/a"}</strong></div>
            <div className="metric-row"><span>Health</span><strong>{host?.telemetry_health_status || "n/a"}</strong></div>
            <div className="metric-row"><span>Plane runtime</span><strong>{host?.telemetry_plane_runtime_health || "n/a"}</strong></div>
            <div className="metric-row"><span>Plane ready</span><strong>{`${host?.telemetry_plane_ready_instance_count ?? 0}/${host?.telemetry_plane_instance_count ?? 0}`}</strong></div>
            <div className="metric-row"><span>Frame age</span><strong>{formatMilliseconds(host?.telemetry_last_frame_age_ms)}</strong></div>
            <div className="metric-row"><span>Cadence</span><strong>{formatMilliseconds(host?.telemetry_adaptive_interval_ms)}</strong></div>
            <div className="metric-row"><span>Cadence reason</span><strong>{host?.telemetry_adaptive_reason || "n/a"}</strong></div>
            <div className="metric-row"><span>Collect</span><strong>{formatMilliseconds(host?.telemetry_collector_duration_ms)}</strong></div>
            <div className="metric-row"><span>Publish</span><strong>{formatMilliseconds(host?.telemetry_publish_duration_ms)}</strong></div>
            <div className="metric-row"><span>Queue delay</span><strong>{formatMilliseconds(host?.telemetry_queue_delay_ms)}</strong></div>
            <div className="metric-row"><span>Controller ingest</span><strong>{formatMilliseconds(host?.telemetry_controller_ingest_delay_ms)}</strong></div>
            <div className="metric-row"><span>Total observed</span><strong>{formatMilliseconds(host?.telemetry_latency_total_ms)}</strong></div>
            <div className="metric-row"><span>Browser receive</span><strong>{formatMilliseconds(host?.telemetry_browser_receive_delay_ms)}</strong></div>
            <div className="metric-row"><span>Browser parse</span><strong>{formatMilliseconds(host?.telemetry_browser_parse_ms, 1)}</strong></div>
            <div className="metric-row"><span>Bus depth</span><strong>{host?.telemetry_bus_depth ?? "n/a"}</strong></div>
            <div className="metric-row"><span>Dropped frames</span><strong>{host?.telemetry_dropped_frames ?? 0}</strong></div>
            <div className="metric-row"><span>Publish errors</span><strong>{host?.telemetry_publish_errors ?? 0}</strong></div>
            <div className="metric-row"><span>Last publish error</span><strong>{host?.telemetry_last_publish_error || "none"}</strong></div>
          </div>
        </section>
        {lanPeers.length > 0 ? (
          <section className="subpanel">
            <div className="subpanel-header">
              <h3>LAN peers</h3>
              <span className="subpanel-meta">Direct transfer visibility reported by this node.</span>
            </div>
            <div className="metric-grid">
              {lanPeers.map((peer) => (
                <div className="metric-row" key={`${host?.node_name}:${peer?.peer_node_name}`}>
                  <span>{peer?.peer_node_name || "peer"}</span>
                  <strong>
                    {peer?.tcp_reachable ? "direct" : peer?.seen_udp ? "partial" : "stale"}
                    {peer?.peer_endpoint ? ` / ${peer.peer_endpoint}` : ""}
                  </strong>
                </div>
              ))}
            </div>
          </section>
        ) : null}
        {unregisteredLanPeers.length > 0 ? (
          <section className="subpanel">
            <div className="subpanel-header">
              <h3>LAN diagnostics</h3>
              <span className="subpanel-meta">{`${unregisteredLanPeers.length} unregistered`}</span>
            </div>
            <div className="metric-grid">
              {unregisteredLanPeers.map((peer) => (
                <div className="metric-row" key={`${host?.node_name}:diagnostic:${peer?.peer_node_name}`}>
                  <span>{peer?.peer_node_name || "peer"}</span>
                  <strong>
                    {peer?.tcp_reachable ? "direct" : peer?.seen_udp ? "partial" : "stale"}
                    {peer?.peer_endpoint ? ` / ${peer.peer_endpoint}` : ""}
                  </strong>
                </div>
              ))}
            </div>
          </section>
        ) : null}
        <NodeAccessActions nodeName={registry?.node_name || host?.node_name} />
        <div className="toolbar">
          {registry?.node_name ? <HostServiceControls host={host} /> : null}
          <button className="ghost-button" type="button" onClick={closeHostOverview}>
            Close
          </button>
        </div>
      </section>
    </div>,
    document.body,
  );
}
