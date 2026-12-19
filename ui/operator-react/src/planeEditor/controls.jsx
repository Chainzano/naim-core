export function FieldHint({ message, severity = "error", id }) {
  if (!message) {
    return null;
  }
  return <div id={id} className={`field-hint is-${severity}`}>{message}</div>;
}

export function InfoLabel({ children, info, id, className = "field-label-title" }) {
  return (
    <span className={className}>
      {children}
      {info ? (
        <span className="field-info" tabIndex={0} aria-label={info}>
          i
          <span className="field-info-tooltip" role="tooltip" id={id}>
            {info}
          </span>
        </span>
      ) : null}
    </span>
  );
}

export function ModelLibraryPicker({ items, selectedPath, onSelect }) {
  const rows = Array.isArray(items) ? items : [];
  if (rows.length === 0) {
    return <FieldHint message="Model Library is empty. Discover or download a model first." severity="warning" />;
  }
  return (
    <div className="model-library-picker">
      <div className="model-library-picker-head">
        <div>Name</div>
        <div>Path</div>
        <div>Summary</div>
      </div>
      <div className="model-library-picker-body">
        {rows.map((item) => {
          const isSelected = selectedPath === item.path;
          return (
            <button
              key={item.path}
              className={`model-library-picker-row${isSelected ? " is-selected" : ""}`}
              type="button"
              onClick={() => onSelect(item)}
            >
              <strong>{item.name || item.path?.split("/").pop() || "model"}</strong>
              <span>{item.path}</span>
              <span>{item.kind || "artifact"}{item.size_bytes ? ` / ${Math.round(item.size_bytes / (1024 * 1024))} MiB` : ""}</span>
            </button>
          );
        })}
      </div>
    </div>
  );
}

export function hostName(host) {
  return String(host?.node_name || host?.nodeName || host?.name || "").trim();
}

export function findHost(hostdHosts, nodeName) {
  return (Array.isArray(hostdHosts) ? hostdHosts : []).find((host) => hostName(host) === nodeName) || null;
}

export function hostRoles(host) {
  const roles = [];
  if (Array.isArray(host?.roles)) {
    roles.push(...host.roles);
  }
  if (Array.isArray(host?.capabilities?.roles)) {
    roles.push(...host.capabilities.roles);
  }
  if (host?.role) {
    roles.push(host.role);
  }
  if (host?.derived_role) {
    roles.push(host.derived_role);
  }
  if (host?.storage_role_enabled) {
    roles.push("storage");
  }
  if (host?.is_worker || host?.worker) {
    roles.push("Worker");
  }
  if (host?.is_storage || host?.storage) {
    roles.push("Storage");
  }
  return roles.map((role) => String(role || "").trim().toLowerCase()).filter(Boolean);
}

export function hostGpuCount(host) {
  const candidates = [
    host?.gpu_count,
    host?.gpuCount,
    host?.resources?.gpu_count,
    host?.telemetry?.gpu_count,
    host?.host?.gpu_count,
  ];
  for (const value of candidates) {
    const number = Number(value);
    if (Number.isFinite(number)) {
      return number;
    }
  }
  if (Array.isArray(host?.gpus)) {
    return host.gpus.length;
  }
  if (Array.isArray(host?.telemetry?.gpus)) {
    return host.telemetry.gpus.length;
  }
  return 0;
}

export function hostConnected(host) {
  if (!host) {
    return false;
  }
  const state = String(host.state || host.status || host.health || "").toLowerCase();
  const sessionState = String(host.session_state || "").toLowerCase();
  if (
    ["offline", "missing", "stale", "critical", "error"].includes(state) ||
    ["offline", "missing", "stale", "disconnected", "expired"].includes(sessionState)
  ) {
    return false;
  }
  return (
    host.connected === true ||
    host.ready === true ||
    state === "connected" ||
    state === "ready" ||
    state === "online" ||
    sessionState === "connected" ||
    Boolean(host.last_seen_at || host.updated_at || host.last_heartbeat_at || host.last_session_at)
  );
}
