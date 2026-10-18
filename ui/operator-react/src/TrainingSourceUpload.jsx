import React, { useEffect, useRef, useState } from "react";
import { sha256 } from "@noble/hashes/sha2.js";
import { bytesToHex } from "@noble/hashes/utils.js";

const send = body => ({method:"POST",headers:{"Content-Type":"application/json"},body:JSON.stringify(body)});
const size = bytes => bytes<1024?`${bytes} B`:`${(bytes / (bytes<1048576?1024:1048576)).toLocaleString(undefined,{maximumFractionDigits:1})} ${bytes<1048576?"KiB":"MiB"}`;
const ended = new Set(["completed","cancelled","expired"]);
function delay(signal) {
  return new Promise((resolve,reject) => {
    const abort=()=>{clearTimeout(timer);reject(new DOMException("Upload paused.","AbortError"));};
    const timer=setTimeout(()=>{signal.removeEventListener("abort",abort);resolve();},250);
    if(signal.aborted) abort(); else signal.addEventListener("abort",abort,{once:true});
  });
}
function base64(bytes) {
  return new Promise((resolve,reject) => {
    const reader=new FileReader();
    reader.onload=()=>resolve(String(reader.result).split(",")[1]);
    reader.onerror=()=>reject(new Error("Cannot read the selected file chunk."));
    reader.readAsDataURL(new Blob([bytes]));
  });
}

export default function TrainingSourceUpload({fetchJson,path,node,disabled,onUse,Help}) {
  const [history,setHistory]=useState([]); const [upload,setUpload]=useState(null);
  const [file,setFile]=useState(null); const [busy,setBusy]=useState(false); const [error,setError]=useState("");
  const [phase,setPhase]=useState(""); const [checked,setChecked]=useState(0);
  const input=useRef(null); const current=useRef(null); const alive=useRef(false);
  const id=React.useId();
  function accept(value) {
    current.current={...current.current,id:value.id};
    if(!alive.current) return;
    setUpload(value);setHistory(items=>[...items.filter(item=>item.id!==value.id),value]);
  }
  useEffect(()=>{
    alive.current=true; let active=true;const abort=new AbortController();
    fetchJson(path("uploads"),{signal:abort.signal}).then(result=>{
      if(!active) return;
      const values=result.uploads.filter(item=>item.node_name===node&&!['cancelled','expired'].includes(item.status));
      setHistory(values);
      const pending=values.filter(item=>!ended.has(item.status)).at(-1);
      if(pending) setUpload(pending);
    }).catch(error=>{if(active&&error.name!=="AbortError")setError(error.message);});
    return()=>{
      active=false;alive.current=false;abort.abort();
      const task=current.current;
      task?.abort?.abort();
      if(task?.abort&&task.id) void fetchJson(path(`uploads/${task.id}/pause`),send({})).catch(()=>{});
    };
  },[fetchJson,path,node]);
  async function run() {
    if(!file) return;
    const abort=new AbortController();current.current={abort,id:upload?.id};setBusy(true);setError("");setChecked(0);
    let value=upload;
    try {
      if(value) {
        value=(await fetchJson(path(`uploads/${value.id}`),{signal:abort.signal})).upload;
        if(value.status==='completed'){accept(value);return;}
        if(file.name!==value.file_name||file.size!==value.size_bytes) throw new Error("Select the same file name and size to resume, or choose New upload.");
        if(['uploading','checking'].includes(value.status)) value=(await fetchJson(path(`uploads/${value.id}/pause`),{...send({}),signal:abort.signal})).upload;
      } else {
        value=(await fetchJson(path("uploads"),{...send({node_name:node,file_name:file.name,size_bytes:file.size,last_modified:file.lastModified}),signal:abort.signal})).upload;
      }
      accept(value);
      const hash=sha256.create();const chunkSize=value.max_chunk_bytes;
      setPhase("Checking the selected file");
      for(let offset=0;offset<value.committed_offset;offset+=chunkSize) {
        abort.signal.throwIfAborted();
        hash.update(new Uint8Array(await file.slice(offset,Math.min(offset+chunkSize,value.committed_offset)).arrayBuffer()));
        setChecked(Math.min(offset+chunkSize,value.committed_offset));
      }
      if(bytesToHex(hash.clone().digest())!==value.prefix_sha256) throw new Error("The selected file differs from the confirmed storage prefix. Choose the original file or start a new upload.");
      if(['paused','failed'].includes(value.status)) value=(await fetchJson(path(`uploads/${value.id}/resume`),{...send({}),signal:abort.signal})).upload;
      accept(value);
      while(value.committed_offset<file.size) {
        abort.signal.throwIfAborted();setPhase("Sending file to storage");
        const offset=value.committed_offset;
        const bytes=new Uint8Array(await file.slice(offset,offset+chunkSize).arrayBuffer());
        hash.update(bytes);const prefix=bytesToHex(hash.clone().digest());
        await fetchJson(path(`uploads/${value.id}/chunk`),{...send({offset,sha256:bytesToHex(sha256(bytes)),prefix_sha256:prefix,data_base64:await base64(bytes)}),signal:abort.signal});
        for(;;) {
          await delay(abort.signal);
          value=(await fetchJson(path(`uploads/${value.id}`),{signal:abort.signal})).upload;accept(value);
          if(['paused','failed','cancelled','expired'].includes(value.status)) throw new Error(value.error||`Upload ${value.status}. Resume from the confirmed storage offset.`);
          if(value.committed_offset===offset+bytes.length&&value.prefix_sha256===prefix) break;
          if(value.committed_offset>offset+bytes.length) throw new Error("Another window advanced this upload. Pause and resume with the selected file.");
        }
      }
      setPhase("Checking the complete file on storage");
      if(value.status!=="checking") value=(await fetchJson(path(`uploads/${value.id}/finish`),{...send({sha256:bytesToHex(hash.digest())}),signal:abort.signal})).upload;
      accept(value);
      while(value.status!=="completed") {
        await delay(abort.signal);
        value=(await fetchJson(path(`uploads/${value.id}`),{signal:abort.signal})).upload;accept(value);
        if(['paused','failed','cancelled','expired'].includes(value.status)) throw new Error(value.error||`Upload ${value.status}. Resume to finish its storage check.`);
      }
      setPhase("File verified on storage");
    } catch(error) {
      if(alive.current) {
        setPhase("Upload paused. Confirmed bytes are retained.");
        if(error.name!=="AbortError") setError(error.message);
      }
      if(value&&!ended.has(value.status)) {
        try {accept((await fetchJson(path(`uploads/${value.id}/pause`),send({}))).upload);} catch { }
      }
    } finally {
      current.current=null;
      if(alive.current) setBusy(false);
    }
  }
  async function cancel() {
    if(!upload||busy) return;setError("");
    try {
      const value=(await fetchJson(path(`uploads/${upload.id}`),{method:"DELETE"})).upload;
      setHistory(items=>items.filter(item=>item.id!==value.id));setUpload(null);setPhase("");
    } catch(error){setError(error.message);}
  }
  const confirmed=upload?.committed_offset||0;
  return <section className="wf-source-upload" aria-label="Upload source file">
    <div className="wf-field-title"><h4>Upload from this device</h4>{Help&&<Help label="Source upload">The file is saved on the selected storage node. Progress shows bytes confirmed by storage. Pause preserves confirmed bytes. To resume after closing this window, select the same file again. Storage checks the complete SHA-256 before the file can be used.</Help>}</div>
    <p className="list-detail">Files stay on {node}. Closing this window pauses an active upload.</p>
    {history.length>0&&<label className="wf-field" htmlFor={`${id}-history`}>Previous uploads<select id={`${id}-history`} className="text-input" disabled={disabled||busy} value={upload?.id||""} onChange={event=>{setUpload(history.find(item=>item.id===event.target.value)||null);setFile(null);setError("");setPhase("");}}><option value="">New upload</option>{history.map(item=><option key={item.id} value={item.id}>{item.file_name} · {item.status} · {size(item.size_bytes)}</option>)}</select></label>}
    <input ref={input} hidden type="file" aria-label="Local source file" onChange={event=>setFile(event.target.files?.[0]||null)} />
    <div className="wf-upload-file"><button className="ghost-button" type="button" disabled={disabled||busy} onClick={()=>input.current.click()} title="Choose local file" aria-label="Choose local file"><svg width="20" height="20" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth="1.6" aria-hidden="true"><path d="M12 16V4m-5 5 5-5 5 5M4 16v4h16v-4" /></svg></button><span>{file?`${file.name} · ${size(file.size)}`:upload?`Select ${upload.file_name} to resume.`:"Choose a dataset file from this device."}</span></div>
    {upload&&<div className="wf-upload-progress"><label htmlFor={`${id}-progress`}>Confirmed on {node}: {size(confirmed)} / {size(upload.size_bytes)}</label><progress id={`${id}-progress`} max={upload.size_bytes} value={confirmed} /><p role="status">{busy&&phase==="Checking the selected file"?`${phase}: ${size(checked)}`:phase||`Upload ${upload.status}`}</p></div>}
    {upload?.status==="completed"&&upload.sha256&&<details><summary>Verified file version</summary><p className="wf-path">SHA-256: {upload.sha256}</p></details>}
    {error&&<p role="alert" className="training-error">{error}</p>}
    <div className="toolbar">
      {upload?.status==='completed'?<button className="primary-button" type="button" disabled={disabled||!upload.source_path} onClick={()=>onUse(upload.source_path)}>Use uploaded file</button>:<button className="primary-button" type="button" disabled={disabled||busy||!file||file.size===0} onClick={run}>{upload?"Resume upload":"Upload file"}</button>}
      {busy&&upload&&<button className="ghost-button" type="button" onClick={()=>current.current?.abort?.abort()}>Pause</button>}
      {busy&&!upload&&<span role="status">Preparing upload on {node}…</span>}
      {!busy&&upload&&!ended.has(upload.status)&&<button className="ghost-button" type="button" disabled={disabled} onClick={cancel}>Cancel upload</button>}
    </div>
  </section>;
}
