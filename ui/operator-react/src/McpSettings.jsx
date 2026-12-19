import React, { useEffect, useRef, useState } from "react";
import { publicPath } from "./publicPath.js";
import "./mcpSettings.css";

const root = "/api/v1/mcp";
const readOnlyModules = ["system", "storage", "events", "notifications"];
// Each user can give the change right of these modules.
const openModules = ["chat", "delegation"];
const blank = () => ({ name: "", model: "", enabled: true, expires_at_unix: 0,
  gpu_limit_hours: 0, permissions: {}, model_delete: "none" });
const hours = (milliseconds = 0) => (milliseconds / 3600000).toLocaleString(undefined, { maximumFractionDigits: 3 });
const timestamp = (seconds) => seconds ? new Date(seconds * 1000).toLocaleString(undefined, { hourCycle: "h23" }) : "Never";
const localDate = (seconds) => {
  if (!seconds) return "";
  const date = new Date(seconds * 1000);
  return new Date(date.getTime() - date.getTimezoneOffset() * 60000).toISOString().slice(0, 16);
};
const inputFrom = (key) => Object.fromEntries(Object.keys(blank()).map((name) => [name, key[name]]));

export default function McpSettings({ fetchJson }) {
  const [catalog, setCatalog] = useState(null);
  const [keys, setKeys] = useState([]);
  const [selected, setSelected] = useState(null);
  const [form, setForm] = useState(null);
  const [all, setAll] = useState(false);
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState("");
  const [message, setMessage] = useState("");
  const [secret, setSecret] = useState("");
  const [confirm, setConfirm] = useState(null);
  const [audit, setAudit] = useState([]);
  const dialog = useRef(null);
  const nameInput = useRef(null);
  const endpoint = new URL(publicPath("/mcp"), window.location.origin).href;
  const admin = catalog?.owner_role === "admin";
  const trainingOperator = admin || catalog?.owner_role === "training_operator";
  const canEdit = !selected || selected.owner_user_id === catalog?.owner_user_id;

  async function reload(includeAll = all) {
    const result = await fetchJson(`${root}/keys${includeAll ? "?all=1" : ""}`);
    setKeys(result.keys);
  }
  useEffect(() => {
    let active = true;
    Promise.all([fetchJson(`${root}/catalog`), fetchJson(`${root}/keys`)])
      .then(([types, result]) => { if (active) { setCatalog(types); setKeys(result.keys); } })
      .catch(() => { if (active) setError("Could not load MCP settings. Try again."); });
    return () => { active = false; };
  }, [fetchJson]);
  useEffect(() => { if (confirm && !dialog.current?.open) dialog.current?.showModal(); }, [confirm]);
  useEffect(() => { if (form) nameInput.current?.focus(); }, [selected?.id, Boolean(form)]);

  function edit(key = null) {
    setSelected(key); setForm(key ? inputFrom(key) : blank());
    setError(""); setMessage(""); setSecret(""); setAudit([]);
  }
  function change(field, value) { setForm((current) => ({ ...current, [field]: value })); }
  function permission(module, right, allowed) {
    change("permissions", { ...form.permissions, [module]: { ...form.permissions[module], [right]: allowed } });
  }
  async function mutation(path, method, body) {
    return fetchJson(path, { method, headers: { "Content-Type": "application/json" }, body: JSON.stringify(body) });
  }
  async function askConfirmation(action, key) {
    if (action === "rotate") { setConfirm({ action, key }); return; }
    setBusy(true); setError("");
    try {
      const impact = await fetchJson(`${root}/keys/${key.id}/impact`);
      setConfirm({ action, key, activeRuns: impact.active_runs });
    } catch { setError("Could not check affected runs. Try again before stopping access."); }
    finally { setBusy(false); }
  }
  async function save(event) {
    event?.preventDefault();
    if (selected && (selected.enabled && !form.enabled || selected.permissions.training?.manage && !form.permissions.training?.manage)) {
      await askConfirmation("save", selected); return;
    }
    await persist();
  }
  async function persist() {
    setBusy(true); setError(""); setMessage("");
    try {
      const value = selected
        ? await mutation(`${root}/keys/${selected.id}`, "PATCH", { ...form, revision: selected.revision })
        : await mutation(`${root}/keys`, "POST", form);
      setSelected(value.key); setForm(inputFrom(value.key));
      setSecret(value.secret || ""); setMessage(value.secret ? "Key created. Copy the secret now; it will not be shown again." : "MCP permissions saved.");
      await reload();
    } catch (problem) { setError(problem.message || "Could not save the MCP key."); }
    finally { setBusy(false); }
  }
  async function act(action, key) {
    setBusy(true); setError(""); setMessage("");
    try {
      const value = await mutation(`${root}/keys/${key.id}/${action}`, "POST", {});
      setSelected(value.key); setForm(action === "revoke" ? null : inputFrom(value.key));
      setSecret(value.secret || "");
      setMessage(action === "revoke" ? "Key revoked. Unfinished runs are stopping." : "Key rotated. The previous secret no longer works.");
      await reload();
    } catch (problem) { setError(problem.message || "Could not change the MCP key."); }
    finally { setBusy(false); }
  }
  async function confirmed() {
    const current = confirm;
    dialog.current?.close(); setConfirm(null);
    if (current.action === "save") await persist();
    else await act(current.action, current.key);
  }
  async function copy(value) {
    try { await navigator.clipboard.writeText(value); setMessage("Copied."); }
    catch { setError("Copy is not available. Select the value and copy it manually."); }
  }

  return <section className="mcp-settings" aria-labelledby="mcp-title">
    <header className="mcp-heading"><div><div className="section-label">External model access</div><h2 id="mcp-title">MCP connections</h2>
      <p>One key per model connection. Each key has its own permissions and shared GPU allowance.</p></div>
      <button type="button" className="primary-button" onClick={() => edit()}>Create key</button></header>
    <div className="mcp-connection subpanel">
      <div><h3>Connect a client</h3><code className="mcp-endpoint">{endpoint}</code>
        <p className="subpanel-meta">Streamable HTTP · Authorization: Bearer YOUR_KEY · Clients must support an API-key header.</p></div>
      <div className="toolbar"><button className="ghost-button" type="button" onClick={() => copy(endpoint)}>Copy address</button>
        <a className="ghost-button" href={publicPath(`${root}/skill.zip`)} download="naim-mcp.zip">Download skill ZIP</a></div>
      <details><summary>Client configuration</summary><pre>{JSON.stringify({ url: endpoint, headers: { Authorization: "Bearer ${NAIM_MCP_API_KEY}" } }, null, 2)}</pre>
        <p>Replace the placeholder using your client's secret or environment setting. The ZIP does not contain a key.</p></details>
    </div>
    <div className="mcp-feedback"><p role="status" aria-live="polite">{message}</p>{error && <p className="error-banner" role="alert">{error}</p>}</div>
    {!catalog ? <p role="status">Loading MCP connections…</p> : <>
      <div className="mcp-list-heading"><h3>Connections</h3><div className="toolbar">
        {admin && <label className="mcp-choice"><input type="checkbox" checked={all} onChange={async (event) => {
          const value = event.target.checked; setAll(value);
          try { await reload(value); } catch { setError("Could not load connections."); }
        }} />All owners</label>}
        <button className="ghost-button" type="button" onClick={() => reload().catch(() => setError("Could not refresh connections."))}>Refresh</button></div></div>
      {!keys.length && <div className="empty-state"><h4>No MCP keys</h4><p>Create a key, select its modules, then connect your external model.</p></div>}
      <ul className="mcp-key-list">{keys.map((key) => <li key={key.id} className={`list-card mcp-key${selected?.id === key.id ? " is-selected" : ""}`}>
        <button type="button" className="mcp-key-open" onClick={() => edit(key)} aria-label={`Open ${key.name}`}>
          <strong>{key.name}</strong><span>{key.model}</span>
          <span className="mcp-key-state">{key.revoked ? "Revoked" : !key.enabled ? "Disabled" : key.expires_at_unix && key.expires_at_unix * 1000 <= Date.now() ? "Expired" : "Enabled"}</span>
          <span className="mcp-key-usage">{hours(key.usage.used_gpu_ms)} / {key.gpu_limit_hours} GPU-h · {hours(key.usage.reserved_gpu_ms)} reserved</span>
          <span className="subpanel-meta">Last used: {timestamp(key.last_used_at_unix)}{all ? ` · Owner ${key.owner_user_id}` : ""}</span>
        </button></li>)}</ul>
      {form && <form className="subpanel mcp-key-editor" onSubmit={save}>
        <div className="mcp-list-heading"><h3>{selected ? selected.name : "New model connection"}</h3><button type="button" className="ghost-button" onClick={() => { setForm(null); setSelected(null); setSecret(""); }}>Close</button></div>
        {secret && <div className="mcp-secret" role="status"><strong>Copy this secret now</strong><code tabIndex={0}>{secret}</code>
          <div className="toolbar"><button type="button" className="primary-button" onClick={() => copy(secret)}>Copy key</button><button type="button" className="ghost-button" onClick={() => setSecret("")}>Hide secret</button></div></div>}
        {selected?.revoked && <p>This key is revoked. Create a new connection to grant access.</p>}
        {!canEdit && <p>Only the owner can edit or rotate this key. An administrator can revoke it.</p>}
        <fieldset disabled={busy || !canEdit || selected?.revoked} className="mcp-fields">
          <legend>Connection settings</legend><div className="mcp-fields-grid">
            <label>Name<input ref={nameInput} className="text-input" maxLength={200} required value={form.name} onChange={(event) => change("name", event.target.value)} /></label>
            <label>Model<input className="text-input" maxLength={200} required value={form.model} onChange={(event) => change("model", event.target.value)} /></label>
            <label>GPU-hour limit<input className="text-input" type="number" min="0" max="1000000" step="any" required value={form.gpu_limit_hours} onChange={(event) => change("gpu_limit_hours", event.target.value === "" ? "" : Number(event.target.value))} aria-describedby="mcp-gpu-help" /></label>
            <label>Expiry (local time)<input className="text-input" type="datetime-local" value={localDate(form.expires_at_unix)} onChange={(event) => change("expires_at_unix", event.target.value ? Math.floor(new Date(event.target.value).getTime() / 1000) : 0)} /></label>
          </div><p id="mcp-gpu-help" className="subpanel-meta">The limit covers every GPU action across this key's runs, including retries and checks. Zero blocks GPU execution. The model cannot increase it.</p>
          <label className="mcp-choice"><input type="checkbox" checked={form.enabled} onChange={(event) => change("enabled", event.target.checked)} />Enable connection</label>
          <fieldset className="mcp-permissions"><legend>Module permissions</legend>
            <div className="mcp-permission-labels" aria-hidden="true"><span>Module</span><span>Read</span><span>Manage</span></div>
            {Object.entries(catalog.modules).map(([module, label]) => <div className="mcp-permission-row" key={module}><strong>{label}</strong>
              {["read", "manage"].map((right) => <label className="mcp-choice" key={right}><input type="checkbox" aria-label={`${label}: ${right}`} checked={Boolean(form.permissions[module]?.[right])}
                disabled={right === "manage" && (readOnlyModules.includes(module) || !(admin || openModules.includes(module) || module === "training" && trainingOperator))}
                onChange={(event) => permission(module, right, event.target.checked)} /><span className="mcp-mobile-label">{right === "read" ? "Read" : "Manage"}</span></label>)}</div>)}
          </fieldset>
          <div className="mcp-delete-field"><label htmlFor="mcp-model-delete">Model deletion</label><select id="mcp-model-delete" className="text-input" value={form.model_delete} onChange={(event) => change("model_delete", event.target.value)}>
            <option value="none">No deletion</option><option value="training" disabled={!trainingOperator}>This key’s extra training artifacts</option><option value="all" disabled={!admin}>Unused models</option>
          </select></div><p className="subpanel-meta">Training cleanup protects the selected model, its dependencies, datasets and objects used by other work.</p>
          <div className="toolbar mcp-editor-actions"><button className="primary-button" type="submit" disabled={busy}>{busy ? "Saving…" : selected ? "Save permissions" : "Create key"}</button>
            {selected && <button className="ghost-button" type="button" onClick={() => askConfirmation("rotate", selected)}>Rotate key</button>}</div>
        </fieldset>
        {selected && <div className="mcp-danger-actions"><button className="ghost-button" type="button" disabled={busy || selected.revoked} onClick={() => askConfirmation("revoke", selected)}>Revoke key</button>
          <button className="ghost-button" type="button" onClick={() => fetchJson(`${root}/keys/${selected.id}/audit`).then((result) => setAudit(result.items)).catch(() => setError("Could not load activity."))}>Show activity</button></div>}
        {audit.length > 0 && <div><h4>Recent activity</h4><ul className="mcp-audit">{audit.map((item) => <li key={item.id}><time>{timestamp(item.at_unix)}</time><strong>{item.operation}</strong><span>HTTP {item.status}</span></li>)}</ul></div>}
      </form>}
    </>}
    <dialog ref={dialog} className="mcp-confirm" onCancel={() => setConfirm(null)} onClose={() => setConfirm(null)} aria-labelledby="mcp-confirm-title">
      <h3 id="mcp-confirm-title">{confirm?.action === "rotate" ? "Rotate this key?" : "Stop access and unfinished runs?"}</h3>
      <p>{confirm?.action === "rotate" ? "The previous secret will stop working. The key's identity, permissions and used GPU time stay the same." : `Unfinished runs created by ${confirm?.key.name || "this key"} will stop. Available results are retained.`}</p>
      {confirm?.action !== "rotate" && <div><h4>Affected runs</h4>{confirm?.activeRuns?.length
        ? <ul>{confirm.activeRuns.map((run) => <li key={run.id}>{run.name || run.id} · {run.status}</li>)}</ul>
        : <p>No unfinished runs.</p>}</div>}
      <div className="toolbar"><button type="button" className="ghost-button" onClick={() => dialog.current?.close()}>Cancel</button><button type="button" className="primary-button" onClick={confirmed}>Confirm</button></div>
    </dialog>
  </section>;
}
