import React, { useCallback, useEffect, useId, useState } from "react";

export default function TrainingControllerLinks({ fetchJson, path, canRegister, onRegistered, Help }) {
  const id = useId();
  const [peers, setPeers] = useState([]);
  const [approval, setApproval] = useState(null);
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState("");
  const [message, setMessage] = useState("");
  const reload = useCallback(async () => {
    if (canRegister) setPeers((await fetchJson(path("controller-links"))).peers || []);
  }, [canRegister, fetchJson, path]);
  useEffect(() => { reload().catch(reason => setError(reason.message)); }, [reload]);
  async function act(operation) {
    setBusy(true); setError(""); setMessage("");
    try { await operation(); await reload(); await onRegistered(); }
    catch (reason) { setError(reason.message); }
    finally { setBusy(false); }
  }
  async function read(event) {
    setError(""); setApproval(null);
    const file = event.target.files?.[0];
    if (!file) return;
    try {
      if (file.size > 65536) throw new Error("Select a controller approval smaller than 64 KiB.");
      const value = JSON.parse(await file.text());
      if (!value.identity?.fingerprint || !value.endpoint || !value.policy) throw new Error("Select a complete controller approval document.");
      setApproval(value);
    } catch (reason) { setError(reason.message); }
  }
  async function identity() {
    const value = (await fetchJson(path("controller-links/identity"))).identity;
    const url = URL.createObjectURL(new Blob([JSON.stringify(value, null, 2)], { type: "application/json" }));
    const link = document.createElement("a"); link.href = url; link.download = "naim-controller-identity.json";
    document.body.append(link); link.click(); link.remove(); setTimeout(() => URL.revokeObjectURL(url), 1000);
    setMessage("Public controller identity saved. It contains no private key.");
  }
  return <section aria-labelledby={`${id}-heading`}>
    <details><summary id={`${id}-heading`}>Checks on another controller</summary>
      <p className="list-detail">An administrator approves the controller, target nodes and exact check containers once. Operators can then add its CUDA checks to a training graph.</p>
      <p role="status">{message}</p>
      {error && <p role="alert" className="training-error">{error}</p>}
      {canRegister ? <>
        <button className="ghost-button" type="button" disabled={busy} onClick={() => act(identity)}>Save public identity</button>
        <ul className="wf-executor-list">{peers.map(peer => <li key={peer.identity.fingerprint}>
          <strong>{peer.name}</strong><span>{peer.active ? "Approved" : "Revoked"}</span><p className="wf-path">{peer.endpoint}</p>
          <p className="list-detail">{peer.policy.nodes.join(" · ")} · Approved check methods: {peer.policy.runtimes.length}</p>
          {peer.active && <div className="toolbar"><button className="ghost-button" type="button" disabled={busy} onClick={() => act(async () => {
            const result = await fetchJson(path(`controller-links/${peer.identity.fingerprint}/check`), { method: "POST" });
            setMessage(`${peer.name}: target nodes — ${result.connection.nodes.length}; check methods — ${result.connection.runtimes.length}. Available checks have been refreshed.`);
          })}>Refresh check methods</button><button className="ghost-button" type="button" disabled={busy} onClick={() => act(async () => {
            await fetchJson(path(`controller-links/${peer.identity.fingerprint}`), { method: "DELETE" }); setMessage(`${peer.name}: approval revoked.`);
          })}>Revoke approval</button></div>}
        </li>)}</ul>
        {!peers.length && <p className="list-detail">No controller links are configured.</p>}
        <form className="wf-executor-registration" onSubmit={event => { event.preventDefault(); act(async () => {
          if (!approval) throw new Error("Select a controller approval document first.");
          await fetchJson(path("controller-links"), { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(approval) });
          setMessage(`${approval.name}: approved. Refresh its check methods to make them available in the graph.`); setApproval(null);
        }); }}>
          <div className="wf-field"><div className="wf-field-title"><label htmlFor={`${id}-approval`}>Controller approval</label>{Help && <Help label="Controller approval">A public configuration document identifies the other controller and limits its nodes, immutable check containers, GPU count, duration and source storage endpoints. Approval is required on both controllers. Do not add worker private keys or passwords.</Help>}</div>
            <input id={`${id}-approval`} type="file" accept="application/json,.json" disabled={busy} onChange={read} />
          </div>
          {approval && <p className="list-detail">{approval.name} · {approval.endpoint} · {approval.policy.nodes?.length || 0} nodes</p>}
          <button className="primary-button" type="submit" disabled={busy}>Approve controller</button>
        </form>
      </> : <p className="list-detail">Controller trust is managed by an administrator. Approved check methods appear in Add action.</p>}
    </details>
  </section>;
}
