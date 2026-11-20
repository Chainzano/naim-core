import { buildDesiredStateV2FromForm } from "./desiredState.js";
import { buildHostNodeOptions } from "./formHelpers.js";
import { buildNewPlaneFormState } from "./formState.js";

export function buildNodeInputListId(fieldName) {
  return `plane-node-options-${fieldName}`;
}

export function NodeNameDatalist({ id, hostdHosts }) {
  const options = buildHostNodeOptions(hostdHosts);
  if (options.length === 0) {
    return null;
  }
  return (
    <datalist id={id}>
      {options.map((host) => (
        <option key={hostName(host)} value={hostName(host)}>
          {hostConnected(host) ? "connected" : "seen"} / {hostRoles(host).join(",") || "no roles"}
        </option>
      ))}
    </datalist>
  );
}

export function updatePlaneDialogForm(setDialog, update) {
  setDialog((current) => {
    const nextForm =
      typeof update === "function" ? update(current.form || buildNewPlaneFormState()) : update;
    return {
      ...current,
      form: nextForm,
      text: JSON.stringify(buildDesiredStateV2FromForm(nextForm), null, 2),
      error: "",
    };
  });
}

export function SectionHeader({ title, description }) {
  return (
    <div className="plane-form-section-header">
      <div className="section-label">{title}</div>
      {description ? <p className="plane-form-section-copy">{description}</p> : null}
    </div>
  );
}

export function AdvancedSection({ title, description, defaultOpen = false, children }) {
  return (
    <details className="plane-advanced-section" open={defaultOpen}>
      <summary className="plane-advanced-summary">
        <span>{title}</span>
      </summary>
      <div className="plane-advanced-body">
        {description ? <p className="plane-form-section-copy">{description}</p> : null}
        {children}
      </div>
    </details>
  );
}

export function FieldHint({ message, severity = "error", id }) {
  if (!message) {
    return null;
  }
  return <div id={id} className={`field-hint is-${severity}`}>{message}</div>;
}

export function InfoLabel({ children, info, htmlFor, className = "field-label-title" }) {
  return (
    <span className={className}>
      {htmlFor ? <span>{children}</span> : children}
      {info ? (
        <span className="field-info" tabIndex={0} aria-label={info}>
          i
          <span className="field-info-tooltip" role="tooltip">
            {info}
          </span>
        </span>
      ) : null}
    </span>
  );
}

export function FieldTitle({ title, info, htmlFor }) {
  return (
    <label className="field-label" htmlFor={htmlFor}>
      <InfoLabel info={info}>{title}</InfoLabel>
    </label>
  );
}

export function FeatureToggle({ title, info, active, disabled = false, disabledLabel, onToggle }) {
  const stateLabel = disabled ? disabledLabel || "Unavailable" : active ? "Enabled" : "Disabled";
  return (
    <button
      className={`plane-feature-toggle${active ? " is-active" : ""}${disabled ? " is-disabled" : ""}`}
      type="button"
      onClick={onToggle}
      disabled={disabled}
      aria-pressed={active}
    >
      <span className="plane-feature-toggle-head">
        <InfoLabel info={info} className="field-label-inline">{title}</InfoLabel>
      </span>
      <span className="plane-feature-toggle-state">{stateLabel}</span>
    </button>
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

export function SectionMeta({ children }) {
  if (!children) {
    return null;
  }
  return <div className="plane-form-section-meta">{children}</div>;
}

export function SectionActions({ children }) {
  return <div className="plane-form-section-actions">{children}</div>;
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

export function peerLinkIsDirect(peerLinks, leftNode, rightNode) {
  const items = Array.isArray(peerLinks?.items) ? peerLinks.items : Array.isArray(peerLinks) ? peerLinks : [];
  return items.some((item) => {
    const text = JSON.stringify(item || {}).toLowerCase();
    if (!text.includes(leftNode.toLowerCase()) || !text.includes(rightNode.toLowerCase())) {
      return false;
    }
    return (
      item?.same_lan === true ||
      item?.bidirectional === true ||
      String(item?.state || item?.status || item?.link_state || "").toLowerCase() === "direct"
    );
  });
}

export function TopologyNodeRows({ nodes, disabled, onChange }) {
  const items = Array.isArray(nodes) ? nodes : [];

  function updateNode(index, key, value) {
    onChange((current) =>
      current.map((item, itemIndex) =>
        itemIndex === index ? { ...item, [key]: value } : item,
      ),
    );
  }

  function addNode() {
    onChange((current) => [
      ...current,
      { name: "", executionMode: "mixed", gpuMemoryText: "" },
    ]);
  }

  function removeNode(index) {
    onChange((current) => current.filter((_, itemIndex) => itemIndex !== index));
  }

  return (
    <div className="plane-form-rows">
      {items.map((node, index) => (
        <div className="plane-form-row" key={`topology-node-${index}`}>
          <input
            className="text-input"
            placeholder="Node name"
            value={node.name}
            onChange={(event) => updateNode(index, "name", event.target.value)}
            disabled={disabled}
          />
          <select
            className="text-input"
            value={node.executionMode}
            onChange={(event) => updateNode(index, "executionMode", event.target.value)}
            disabled={disabled}
          >
            <option value="mixed">mixed</option>
            <option value="infer-only">infer-only</option>
            <option value="worker-only">worker-only</option>
          </select>
          <input
            className="text-input"
            placeholder="gpu0=24576,gpu1=24576"
            value={node.gpuMemoryText}
            onChange={(event) => updateNode(index, "gpuMemoryText", event.target.value)}
            disabled={disabled}
          />
          <button
            className="ghost-button"
            type="button"
            onClick={() => removeNode(index)}
            disabled={disabled}
          >
            Remove
          </button>
        </div>
      ))}
      <button className="ghost-button" type="button" onClick={addNode} disabled={disabled}>
        Add node
      </button>
    </div>
  );
}

export function WorkerAssignmentRows({ assignments, disabled, onChange }) {
  const items = Array.isArray(assignments) ? assignments : [];

  function updateAssignment(index, key, value) {
    onChange((current) =>
      current.map((item, itemIndex) =>
        itemIndex === index ? { ...item, [key]: value } : item,
      ),
    );
  }

  function addAssignment() {
    onChange((current) => [...current, { node: "", gpuDevice: "" }]);
  }

  function removeAssignment(index) {
    onChange((current) => current.filter((_, itemIndex) => itemIndex !== index));
  }

  return (
    <div className="plane-form-rows">
      {items.map((assignment, index) => (
        <div className="plane-form-row" key={`worker-assignment-${index}`}>
          <input
            className="text-input"
            placeholder="Node name"
            value={assignment.node}
            onChange={(event) => updateAssignment(index, "node", event.target.value)}
            disabled={disabled}
          />
          <input
            className="text-input"
            placeholder="GPU device"
            value={assignment.gpuDevice}
            onChange={(event) => updateAssignment(index, "gpuDevice", event.target.value)}
            disabled={disabled}
          />
          <button
            className="ghost-button"
            type="button"
            onClick={() => removeAssignment(index)}
            disabled={disabled}
          >
            Remove
          </button>
        </div>
      ))}
      <button className="ghost-button" type="button" onClick={addAssignment} disabled={disabled}>
        Add assignment
      </button>
    </div>
  );
}
