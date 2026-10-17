import React, { useEffect, useId, useState } from "react";

export default function TrainingRuntime({ fetchJson, path, canRegister }) {
  const [image, setImage] = useState("");
  const [installed, setInstalled] = useState("");
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState("");
  const [message, setMessage] = useState("");
  const id = useId();
  useEffect(() => {
    let active = true;
    fetchJson(path("runtime")).then(value => {
      if (active) { setImage(value.image || ""); setInstalled(value.image || ""); }
    }).catch(reason => { if (active) setError(reason.message); });
    return () => { active = false; };
  }, [fetchJson, path]);
  async function save(event) {
    event.preventDefault(); setBusy(true); setError(""); setMessage("");
    try {
      const value = await fetchJson(path("runtime"), { method: "PUT", headers: { "Content-Type": "application/json" }, body: JSON.stringify({ image: image.trim() }) });
      setInstalled(value.image); setImage(value.image);
      setMessage("Runtime saved for new runs. Recovery can select it explicitly.");
    } catch (reason) { setError(reason.message); } finally { setBusy(false); }
  }
  return <section aria-labelledby={`${id}-title`}>
    <h4 id={`${id}-title`}>Native speech runtime</h4>
    <p className="list-detail">This container runs the native speech actions. Registered executors use the container in their own description. Each run keeps its saved versions.</p>
    {installed ? <details><summary>Configured container</summary><p className="wf-path">{installed}</p></details> : <p>No native runtime is configured.</p>}
    <p role="status">{message}</p>
    {error && <p role="alert" className="training-error">{error}</p>}
    {canRegister && <form onSubmit={save} className="wf-executor-registration">
      <div className="wf-field"><label htmlFor={`${id}-image`}>Container with SHA-256 digest</label>
        <input id={`${id}-image`} className="text-input" value={image} onChange={event => setImage(event.target.value)} required disabled={busy} spellCheck={false} aria-describedby={`${id}-help`} />
        <p id={`${id}-help`} className="list-detail">Use the immutable reference from the release. Saving a reference does not verify its training methods.</p>
      </div>
      <button type="submit" className="primary-button" disabled={busy || image.trim() === installed}>{busy ? "Saving…" : "Save runtime"}</button>
    </form>}
  </section>;
}
