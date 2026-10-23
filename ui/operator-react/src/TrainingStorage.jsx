import React, { useEffect, useId, useRef, useState } from "react";

const gib = value => Number.isFinite(value) ? `${new Intl.NumberFormat(undefined, { maximumFractionDigits: 1 }).format(value / 1024 ** 3)} GiB` : "Not measured";
const send = body => ({ method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(body) });

function StoragePolicy({ node, fetchJson, path, onSaved }) {
  const id = useId();
  const [policy, setPolicy] = useState(node.policy);
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState("");
  async function save(event) {
    event.preventDefault(); setBusy(true); setError("");
    try {
      await fetchJson(path(`storage/policy/${encodeURIComponent(node.node_name)}`), { ...send(policy), method: "PUT" });
      onSaved();
    } catch (error) { setError(error.message); }
    finally { setBusy(false); }
  }
  return <details className="wf-storage-policy"><summary>Storage settings · {node.node_name}</summary>
    <form onSubmit={save} className="wf-storage-settings">
      <label><input type="checkbox" checked={policy.automatic_cleanup} disabled={busy} onChange={event => setPolicy(value => ({ ...value, automatic_cleanup: event.target.checked }))} /> Release unused local copies automatically</label>
      <div className="wf-field"><label htmlFor={`${id}-gib`}>Minimum free reserve · GiB</label><input id={`${id}-gib`} className="text-input" type="number" min="0" max="1048576" step="any" required disabled={busy} value={policy.reserve_gib} onChange={event => setPolicy(value => ({ ...value, reserve_gib: Number(event.target.value) }))} /></div>
      <div className="wf-field"><label htmlFor={`${id}-percent`}>Minimum free reserve · %</label><input id={`${id}-percent`} className="text-input" type="number" min="0" max="50" step="any" required disabled={busy} value={policy.reserve_percent} onChange={event => setPolicy(value => ({ ...value, reserve_percent: Number(event.target.value) }))} /></div>
      <p className="list-detail">NAIM keeps the larger reserve. Permanent storage copies and active inputs are protected.</p>
      <button type="submit" className="ghost-button" disabled={busy}>{busy ? "Saving storage settings…" : "Save storage settings"}</button>
      {error && <p role="alert">{error}</p>}
    </form>
  </details>;
}

export default function TrainingStorage({ runId, fetchJson, path, canManage, canConfigure, nodeNames = [] }) {
  const previewButton = useRef(null);
  const activeRun = useRef(runId);
  activeRun.current = runId;
  const [nodes, setNodes] = useState([]);
  const [plan, setPlan] = useState(null);
  const [error, setError] = useState("");
  const [busy, setBusy] = useState(false);
  const [reload, setReload] = useState(0);
  useEffect(() => {
    let active = true;
    async function read() {
      try {
        const response = await fetchJson(path(`runs/${encodeURIComponent(runId)}/storage/status`));
        if (active) { setNodes(response.nodes || []); setError(""); }
      } catch (error) { if (active) setError(error.message); }
    }
    read(); const timer = window.setInterval(read, 30000);
    return () => { active = false; window.clearInterval(timer); };
  }, [runId, fetchJson, path, reload]);
  useEffect(() => { setPlan(null); setError(""); setBusy(false); }, [runId]);
  useEffect(() => {
    if (!plan || !["queued", "running"].includes(plan.state)) return;
    let active = true;
    const timer = window.setInterval(async () => {
      try {
        const response = await fetchJson(path(`runs/${encodeURIComponent(runId)}/storage/status`), send({ plan_id: plan.id }));
        if (active) setPlan(response.plan);
      } catch (error) { if (active) setError(error.message); }
    }, 5000);
    return () => { active = false; window.clearInterval(timer); };
  }, [plan?.id, plan?.state, runId, fetchJson, path]);
  useEffect(() => {
    if (!busy && ["completed", "failed", "stopped"].includes(plan?.state)) previewButton.current?.focus();
  }, [plan?.state, busy]);
  async function action(kind) {
    setBusy(true); setError("");
    try {
      const response = await fetchJson(path(`runs/${encodeURIComponent(runId)}/storage/${kind}`), send(kind === "execute" || kind === "cancel" ? { plan_id: plan.id } : {}));
      if (activeRun.current !== runId) return;
      setPlan(response.plan); setReload(value => value + 1);

    } catch (error) { if (activeRun.current === runId) setError(error.message); }
    finally { if (activeRun.current === runId) setBusy(false); }
  }
  const working = busy || ["queued", "running"].includes(plan?.state);
  if (!nodes.length && !error) return null;
  return <section className="wf-storage-summary" aria-label="Training storage">
    <details open={nodes.some(node => node.pressure) || undefined}><summary>Disk use and local cleanup</summary>
    <div className="wf-storage-heading"><div><h4>Training storage</h4><p className="list-detail">Working copies stay on compute nodes. Checked results and recovery data stay on storage.</p></div>
      <div className="toolbar"><button type="button" className="ghost-button" disabled={busy} onClick={() => setReload(value => value + 1)}>Refresh storage</button>{canManage && <button ref={previewButton} type="button" className="ghost-button" disabled={working} onClick={() => action("plan")}>Preview local cleanup</button>}</div></div>
    {error && <p role="alert">{error}</p>}
    <div className="wf-storage-nodes">{nodes.filter(node => !nodeNames.length || nodeNames.includes(node.node_name)).map(node => <article key={node.node_name} className="wf-storage-node">
      <div className="wf-storage-heading"><h5>{node.node_name}</h5><span className="list-detail">{node.measurement_status === "current" ? node.pressure ? "Low free space" : "Above safety reserve" : "Waiting for current measurement"}</span></div>
      <dl className="training-run-stats"><div><dt>Free</dt><dd>{gib(node.free_bytes)}</dd></div><div><dt>Reserved for writes</dt><dd>{gib(node.reserved_bytes)}</dd></div><div><dt>Safety reserve</dt><dd>{gib(node.reserve_bytes)}</dd></div><div><dt>Local input cache</dt><dd>{gib(node.cache?.allocated_bytes)}</dd></div><div><dt>Unpinned cache</dt><dd>{gib(node.cache?.reclaimable_bytes)}</dd></div><div><dt>Working files · allocated</dt><dd>{gib(node.cache?.workspace_complete ? node.cache.workspace_allocated_bytes : undefined)}</dd></div></dl>
      {node.cache?.measured_at_ms && <p className="list-detail">File inventory: {new Date(node.cache.measured_at_ms).toLocaleTimeString(undefined, {hourCycle:"h23"})}. Shared input files are counted in the cache once.</p>}
      {node.pressure && <p role="status">New work waits for space. NAIM can release verified local copies when their consumers finish.</p>}
      {canConfigure && <StoragePolicy node={node} fetchJson={fetchJson} path={path} onSaved={() => setReload(value => value + 1)} />}
    </article>)}</div>
    {plan && <div className="wf-storage-plan"><p role="status">Local cleanup: {plan.state}. Workspaces selected: {plan.items?.length || 0}. Retained: {(plan.retained?.length || 0) + (plan.items || []).filter(item => item.state === "retained").length}.</p>
      {plan.message && <p role="alert">{plan.message}</p>}
      {["queued", "running"].includes(plan.state) && <button type="button" className="ghost-button" disabled={busy} onClick={() => action("cancel")}>Stop local cleanup</button>}
      {["failed", "stopped"].includes(plan.state) && <button type="button" className="ghost-button" disabled={busy} onClick={() => action("execute")}>Resume checked cleanup</button>}
      {plan.state === "preview" && <><p>Remove only these checked local working copies. Keep permanent files, logs and recovery data on storage.</p><button type="button" className="ghost-button" disabled={working || !plan.items?.length} onClick={() => action("execute")}>Release previewed local copies</button></>}
      <details><summary>Workspaces and retention reasons</summary><ul>{[...(plan.items || []), ...(plan.retained || [])].map(item => <li key={item.job_id}><span className="wf-path">{item.job_id}</span> — {item.reason || item.state}</li>)}</ul></details>
    </div>}
    </details>
  </section>;
}
