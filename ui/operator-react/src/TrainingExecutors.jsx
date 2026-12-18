import React, { useCallback, useEffect, useId, useState } from "react";
import TrainingRuntime from "./TrainingRuntime.jsx";
import TrainingCredentials from "./TrainingCredentials.jsx";
import TrainingControllerLinks from "./TrainingControllerLinks.jsx";

export default function TrainingExecutors({ fetchJson, path, canManage, canRegister, onRegistered, Help }) {
  const [executors, setExecutors] = useState([]);
  const [manifest, setManifest] = useState(null);
  const [image, setImage] = useState("");
  const [error, setError] = useState("");
  const [busy, setBusy] = useState(false);
  const [message, setMessage] = useState("");
  const id = useId();
  const reload = useCallback(async () => setExecutors((await fetchJson(path("executors"))).executors || []), [fetchJson, path]);
  useEffect(() => { reload().catch(reason => setError(reason.message)); }, [reload]);
  async function read(event) {
    setError(""); setMessage("");
    const file = event.target.files?.[0];
    if (!file) return;
    try {
      if (file.size > 1024 * 1024) throw new Error("Select an executor description smaller than 1 MiB.");
      const value = JSON.parse(await file.text());
      if (!value.id || !Array.isArray(value.operations)) throw new Error("Select the executor description supplied with its container.");
      setManifest(value); setImage(value.image || "");
    } catch (reason) { setManifest(null); setError(reason.message); }
  }
  async function register(event) {
    event.preventDefault(); setBusy(true); setError(""); setMessage("");
    try {
      if (!manifest) throw new Error("Select an executor description first.");
      await fetchJson(path(`executors/${encodeURIComponent(manifest.id)}`), {
        method: "PUT", headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ ...manifest, image }),
      });
      await reload(); await onRegistered();
      setMessage(`${manifest.label} is registered. Its operations are available in Add action.`);
    } catch (reason) { setError(reason.message); } finally { setBusy(false); }
  }
  return <section className="wf-executors" aria-labelledby={`${id}-heading`}>
    <TrainingRuntime fetchJson={fetchJson} path={path} canRegister={canRegister} />
    {canManage && <TrainingCredentials fetchJson={fetchJson} path={path} canRegister={canRegister} onRegistered={onRegistered} Help={Help} />}
    <TrainingControllerLinks fetchJson={fetchJson} path={path} canRegister={canRegister} onRegistered={onRegistered} Help={Help} />
    <h4 id={`${id}-heading`}>Training executors</h4>
    <p className="list-detail">Executors provide preparation, training and evaluation methods. Each run retains the exact selected version.</p>
    <p role="status">{message}</p>
    {error && <p role="alert" className="training-error">{error}</p>}
    {executors.length ? <ul className="wf-executor-list">{executors.map(item => <li key={item.id}>
      <strong>{item.label}</strong><span>Version {item.version} · Registered</span>
      <p>{item.description}</p><p className="list-detail">{item.operations.map(operation => operation.label).join(" · ")}</p>
      <details><summary>Container identity</summary><p className="wf-path">{item.image}</p></details>
    </li>)}</ul> : <p>No executors are registered. An administrator can add a container and its description below.</p>}
    {canRegister ? <form className="wf-executor-registration" onSubmit={register}>
      <div className="wf-field"><label htmlFor={`${id}-manifest`}>Executor description</label>
        <input id={`${id}-manifest`} type="file" accept="application/json,.json" disabled={busy} onChange={read} />
        <p className="list-detail">Select the JSON description supplied with the ready container.</p>
      </div>
      {manifest && <><p><strong>{manifest.label}</strong> · {manifest.operations.length} operations</p>
        <div className="wf-field"><label htmlFor={`${id}-image`}>Container with SHA-256 digest</label>
          <input id={`${id}-image`} className="text-input" value={image} disabled={busy} onChange={event => setImage(event.target.value)} spellCheck={false} />
          <p className="list-detail">Use an immutable image reference. Registering it does not run training or prove model quality.</p>
        </div></>}
      <button type="submit" className="primary-button" disabled={busy}>{busy ? "Registering…" : "Register executor"}</button>
    </form> : <p className="list-detail">An administrator manages executor registration. Training operators can use registered operations.</p>}
  </section>;
}
