import React, { useEffect, useId, useRef, useState } from "react";
import { createPortal } from "react-dom";
import TrainingSourceUpload from "./TrainingSourceUpload.jsx";

function Icon({ kind }) {
  const paths = { folder:"M3 7h7l2 2h9v11H3zM3 7V4h7l2 3", close:"m6 6 12 12M6 18 18 6", up:"m6 12 6-6 6 6M12 6v14", select:"m5 12 4 4L19 6", file:"M6 3h8l4 4v14H6zM14 3v5h5", previous:"m15 5-7 7 7 7", next:"m9 5 7 7-7 7" };
  return <svg width="20" height="20" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth="1.6" strokeLinecap="round" strokeLinejoin="round" aria-hidden="true"><path d={paths[kind]} /></svg>;
}

export default function TrainingStorageSource({ id, value = "", onChange, onBlur, onFocus, disabled, readonly, required, rawErrors = [], registry }) {
  const { fetchJson, path, storageNode, Help } = registry.formContext;
  const [open, setOpen] = useState(false); const [location, setLocation] = useState(""); const [cursor, setCursor] = useState("");
  const [previous, setPrevious] = useState([]);
  const [showUpload,setShowUpload]=useState(false);
  const [listing, setListing] = useState(null); const [busy, setBusy] = useState(false); const [error, setError] = useState(""); const [reload, setReload] = useState(0);
  const dialog = useRef(null); const trigger = useRef(null); const title = useId();
  useEffect(() => {
    if (!open) return;
    dialog.current.showModal();
    return () => { dialog.current?.close(); trigger.current?.focus(); };
  }, [open]);
  useEffect(() => {
    if (!open || !storageNode) return;
    let active = true; const abort = new AbortController();
    setBusy(true); setError(""); setListing(null);
    async function load() {
      try {
        const queued = await fetchJson(path("storage/browse"), { method:"POST", headers:{ "Content-Type":"application/json" },
          body:JSON.stringify({ node_name:storageNode, relative_path:location, cursor }), signal:abort.signal });
        const deadline = Date.now() + 90000;
        while (active) {
          const result = await fetchJson(path(`storage/browse/${queued.assignment_id}`), { signal:abort.signal });
          if (!active) return;
          if (result.status === "applied" && result.listing) { setListing(result.listing); return; }
          if (["failed", "cancelled", "superseded"].includes(result.status)) throw new Error(result.message || "The storage node could not read this directory.");
          if (Date.now() >= deadline) throw new Error("The storage node did not reply. Check its connection and try again.");
          await new Promise(resolve => setTimeout(resolve, 750));
        }
      } catch (error) { if (active && error.name !== "AbortError") setError(error.message); }
      finally { if (active) setBusy(false); }
    }
    load();
    return () => { active = false; abort.abort(); };
  }, [open, storageNode, location, cursor, reload, fetchJson, path]);
  function navigate(next) { setLocation(next); setCursor(""); setPrevious([]); }
  function select(relative) {
    const current = listing.relative_path ? listing.path.slice(0, -listing.relative_path.length) : listing.path + "/";
    onChange(current + relative); setOpen(false);
  }
  const unavailable = disabled || readonly;
  return <div className="wf-storage-source">
    <input id={id} className="text-input" value={value} required={required} disabled={disabled} readOnly={readonly} aria-invalid={rawErrors.length > 0}
      onChange={event => onChange(event.target.value)} onBlur={event => onBlur?.(id, event.target.value)} onFocus={event => onFocus?.(id, event.target.value)} />
    <button ref={trigger} className="ghost-button" type="button" disabled={unavailable || !storageNode} title={storageNode ? `Browse ${storageNode}` : "Select a source storage node first"}
      aria-label="Browse source storage" onClick={() => { navigate(""); setOpen(true); }}><Icon kind="folder" /></button>
    {open && createPortal(<dialog ref={dialog} className="wf-storage-dialog" aria-labelledby={title} onCancel={() => setOpen(false)}>
      <header><div><p className="eyebrow">Source storage · {storageNode}</p><h3 id={title}>Choose a file or dataset folder</h3></div>
        <button className="ghost-button" type="button" aria-label="Close storage browser" title="Close" onClick={() => setOpen(false)}><Icon kind="close" /></button></header>
      <details className="wf-upload-disclosure" open={showUpload} onToggle={event=>setShowUpload(event.currentTarget.open)}><summary>Upload a source file</summary>{showUpload&&<TrainingSourceUpload key={storageNode} fetchJson={fetchJson} path={path} node={storageNode} disabled={unavailable} Help={Help} onUse={source=>{onChange(source);setOpen(false);}} />}</details>
      <nav aria-label="Storage location"><button className="ghost-button" type="button" disabled={!location || busy} aria-label="Parent directory" title="Parent directory" onClick={() => navigate(location.split("/").slice(0,-1).join("/"))}><Icon kind="up" /></button><span>/{location}</span></nav>
      {busy && <p role="status">Waiting for {storageNode}…</p>}
      {error && <div role="alert"><p>{error}</p><button className="ghost-button" type="button" onClick={() => setReload(reload + 1)}>Try again</button></div>}
      {listing && <><ul className="wf-storage-entries" aria-label="Storage files">{listing.entries.map(entry => <li key={entry.relative_path}>
        <button className="wf-storage-entry" type="button" onClick={() => entry.directory ? navigate(entry.relative_path) : select(entry.relative_path)}><Icon kind={entry.directory ? "folder" : "file"} /><span>{entry.name}</span></button>
        <span className="list-detail">{entry.directory ? "Folder" : `${(entry.size_bytes / 1048576).toLocaleString(undefined, { maximumFractionDigits:1 })} MiB`}</span>
        <button className="ghost-button" type="button" aria-label={`Select ${entry.name}`} title={`Select ${entry.name}`} onClick={() => select(entry.relative_path)}><Icon kind="select" /></button>
      </li>)}</ul>
        {!listing.entries.length && <p>This directory is empty.</p>}
        {listing.omitted_invalid_names > 0 && <p role="status">Some names use an unsupported text encoding and are not listed.</p>}
        <footer><button className="primary-button" type="button" disabled={!listing.relative_path} onClick={() => select(listing.relative_path)}>Use this folder</button>
          <div className="toolbar"><button className="ghost-button" type="button" disabled={!previous.length} aria-label="Previous page" title="Previous page" onClick={() => { setCursor(previous.at(-1)); setPrevious(previous.slice(0,-1)); }}><Icon kind="previous" /></button>
            <button className="ghost-button" type="button" disabled={!listing.more} aria-label="Next page" title="Next page" onClick={() => { setPrevious([...previous,cursor]); setCursor(listing.next_cursor); }}><Icon kind="next" /></button></div></footer>
      </>}
    </dialog>, document.body)}
  </div>;
}
