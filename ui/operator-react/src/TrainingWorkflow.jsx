import React, { useCallback, useEffect, useId, useMemo, useRef, useState } from "react";
import { ReactFlow, Background, Controls, Handle, Position, applyNodeChanges } from "@xyflow/react";
import "@xyflow/react/dist/style.css";
import "./trainingWorkflow.css";
import { publicPath } from "./publicPath.js";

const send = (method, body) => ({ method, headers: { "Content-Type": "application/json" }, body: JSON.stringify(body) });
const copy = (value) => JSON.parse(JSON.stringify(value));
const statusText = (value = "pending") => value.replaceAll("_", " ");
const number = (value) => Number.isFinite(value) ? value.toFixed(3) : "—";

export function FieldHelp({ label, children }) {
  const id = useId(); const [open, setOpen] = useState(false); const trigger = useRef(null); const box = useRef(null);
  useEffect(() => {
    if (!open) return;
    box.current?.focus();
    const close = (event) => { if (event.key === "Escape") { event.stopPropagation(); setOpen(false); trigger.current?.focus(); } };
    document.addEventListener("keydown", close);
    return () => document.removeEventListener("keydown", close);
  }, [open]);
  return <span className="wf-help"><button ref={trigger} className="wf-help-trigger" type="button" aria-label={`Explain ${label}`} aria-expanded={open} aria-controls={id} onClick={() => setOpen(!open)}>?</button>
    {open && <span ref={box} id={id} className="wf-help-popup" role="dialog" aria-label={`${label} explanation`} tabIndex={-1}>
      <strong>{label}</strong><span>{children}</span><button type="button" className="ghost-button" onClick={() => { setOpen(false); trigger.current?.focus(); }}>Close explanation</button>
    </span>}</span>;
}

function WorkflowNode({ data, selected }) {
  const { definition, stage, label } = data;
  return <div className={`wf-node ${selected ? "is-selected" : ""}`}>
    <div className="wf-node-title"><span className="wf-node-mark" aria-hidden="true">◇</span><strong>{label || definition.label}</strong></div>
    <span className={`wf-status wf-status-${stage?.status || "draft"}`}>{statusText(stage?.status || "draft")}</span>
    <p>{definition.description}</p>
    {definition.inputs.map((port, i) => <React.Fragment key={port.key}><Handle type="target" position={Position.Left} id={port.key} style={{ top: 112 + i * 30 }} /><span className="wf-port" style={{ top: 101 + i * 30 }}>{port.key.replaceAll("_", " ")}{port.required ? "" : " · optional"}</span></React.Fragment>)}
    <Handle type="source" position={Position.Right} id="output" /><span className="wf-output">{definition.output}</span>
    {stage?.job && <small>{stage.job.phase}{stage.job.latest_metrics?.step != null ? ` · step ${stage.job.latest_metrics.step}` : ""}</small>}
  </div>;
}
const nodeTypes = { workflow: WorkflowNode };

export function arrangeWorkflow(graph) {
  const depth = new Map(); const pending = [...graph.nodes]; let pass = 0;
  while (pending.length && pass++ <= graph.nodes.length) {
    for (let i = pending.length - 1; i >= 0; i--) {
      const node = pending[i]; const parents = graph.edges.filter((e) => e.target === node.id).map((e) => e.source);
      if (parents.every((id) => depth.has(id))) { depth.set(node.id, parents.length ? Math.max(...parents.map((id) => depth.get(id))) + 1 : 0); pending.splice(i, 1); }
    }
  }
  const rows = new Map();
  return { ...graph, nodes: graph.nodes.map((node) => { const column = depth.get(node.id) || 0; const row = rows.get(column) || 0; rows.set(column, row + 1); return { ...node, position: { x: column * 330, y: row * 280 } }; }) };
}

export function workflowTemplate(kind, definitions) {
  const create = (id, type, values = {}) => ({ id, type, version: 1, settings: { ...Object.fromEntries(definitions.find((b) => b.type === type).fields.map((f) => [f.key, copy(f.default)])), ...values }, position: { x: 0, y: 0 } });
  const edge = (source, target, targetHandle) => ({ id: `${source}-${target}-${targetHandle}`, source, target, targetHandle, sourceHandle: "output" });
  const nodes = [create("model", "model"), create("dataset", "dataset"), create("inputs", "verify"), create("training", "train", { method: kind === "speech" ? "ctc_head" : "sft_lora" })];
  const edges = [edge("model", "training", "model"), edge("dataset", "inputs", "dataset"), edge("inputs", "training", "dataset")];
  if (kind === "speech") {
    nodes.push(create("evaluation", "evaluate"), create("save", "publish"));
    edges.push(edge("training", "evaluation", "model"), edge("inputs", "evaluation", "dataset"), edge("training", "save", "model"), edge("evaluation", "save", "check"));
  } else { nodes.push(create("save", "publish")); edges.push(edge("training", "save", "model")); }
  return arrangeWorkflow({ nodes, edges });
}

export default function TrainingWorkflow({ fetchJson, path, nodes = [], models = [], jobs = [], observations = [], runId = "", onStarted }) {
  const [definitions, setDefinitions] = useState([]); const [draft, setDraft] = useState(null); const [drafts, setDrafts] = useState([]);
  const [selected, setSelected] = useState(""); const [mode, setMode] = useState(() => window.matchMedia("(max-width: 800px)").matches ? "list" : "graph");
  const [catalog, setCatalog] = useState(false); const [search, setSearch] = useState(""); const [error, setError] = useState("");
  const [saveState, setSaveState] = useState("Saved"); const [validation, setValidation] = useState(null); const [busy, setBusy] = useState(false);
  const [run, setRun] = useState(null); const [expanded, setExpanded] = useState(false); const [past, setPast] = useState([]); const [future, setFuture] = useState([]);
  const latest = useRef(null); const revision = useRef(0); const savedEdit = useRef(0); const edits = useRef(0); const saving = useRef(null); const alive = useRef(true); const timer = useRef(null);
  const graph = draft?.graph || { nodes: [], edges: [] }; const readOnly = Boolean(runId || run);
  const byType = useMemo(() => new Map(definitions.map((item) => [item.type, item])), [definitions]);
  const current = graph.nodes.find((node) => node.id === selected); const definition = current && byType.get(current.type);
  const currentStage = run?.stages?.find((stage) => stage.key === selected);
  function accept(value) { latest.current = value; revision.current = value.revision; savedEdit.current = edits.current; setDraft(value); setSaveState("Saved"); setSelected(value.graph.nodes[0]?.id || ""); setPast([]); setFuture([]); }
  useEffect(() => {
    alive.current = true; let active = true;
    Promise.all([fetchJson(path("blocks")), fetchJson(path("drafts"))]).then(([catalogue, result]) => {
      if (!active) return; setDefinitions(catalogue.blocks); setDrafts(result.drafts || []);
      if (!runId && result.drafts?.length) accept(result.drafts[0]);
    }).catch((e) => { if (active) setError(e.message); });
    return () => { active = false; alive.current = false; clearTimeout(timer.current); };
  }, [fetchJson, path, runId]);
  useEffect(() => {
    if (!runId) return; let active = true;
    const poll = async () => { try { const response = await fetchJson(path(`runs/${encodeURIComponent(runId)}/snapshot`)); if (active) { setRun(response.run); setDraft({ graph: response.run.graph, output_name: response.run.output_name }); } } catch (e) { if (active) setError(e.message); } };
    poll(); const interval = setInterval(poll, 5000); return () => { active = false; clearInterval(interval); };
  }, [runId, fetchJson, path]);
  async function flush() {
    clearTimeout(timer.current);
    if (saving.current) await saving.current;
    if (!latest.current || savedEdit.current === edits.current) return latest.current;
    const task = (async () => {
      while (savedEdit.current !== edits.current) {
        const version = edits.current; const value = { ...latest.current, revision: revision.current }; setSaveState("Saving…");
        const response = await fetchJson(path(`drafts/${encodeURIComponent(value.id)}`), send("PATCH", value));
        revision.current = response.draft.revision; savedEdit.current = version;
        latest.current = { ...latest.current, revision: revision.current };
        if (alive.current) { setDraft(latest.current); setSaveState(savedEdit.current === edits.current ? "Saved" : "Saving…"); }
      }
      return latest.current;
    })(); saving.current = task;
    try { return await task; } catch (e) { setSaveState("Not saved"); throw e; } finally { saving.current = null; }
  }
  function update(values) { const value = { ...latest.current, ...values }; latest.current = value; edits.current++; setDraft(value); setSaveState("Unsaved changes"); setValidation(null); clearTimeout(timer.current); timer.current = setTimeout(() => flush().catch((e) => setError(e.message)), 600); }
  function changeGraph(value, remember = true) { if (readOnly) return; if (remember) { setPast((items) => [...items.slice(-39), copy(graph)]); setFuture([]); } update({ graph: value }); }
  async function act(action) { setBusy(true); setError(""); try { await action(); } catch (e) { setError(e.message); } finally { setBusy(false); } }
  async function create(kind) { await flush(); const response = await fetchJson(path("drafts"), send("POST", { output_name: kind === "speech" ? "Speech training" : "LoRA training", gpu_budget_hours: 2, graph: workflowTemplate(kind, definitions) })); accept(response.draft); setDrafts((items) => [response.draft, ...items]); }
  function connect(connection) {
    const source = graph.nodes.find((node) => node.id === connection.source); const target = graph.nodes.find((node) => node.id === connection.target);
    const port = byType.get(target?.type)?.inputs.find((item) => item.key === connection.targetHandle);
    if (!source || source.id === target.id || !port || port.type !== byType.get(source.type)?.output) { setError("Connect a matching output to this input."); return; }
    const edges = graph.edges.filter((e) => e.target !== connection.target || e.targetHandle !== connection.targetHandle);
    const reaches = (id, visited = new Set()) => { if (id === source.id) return true; if (visited.has(id)) return false; visited.add(id); return edges.filter((e) => e.source === id).some((e) => reaches(e.target, visited)); };
    if (reaches(target.id)) { setError("This connection creates a cycle. Connect an earlier output instead."); return; }
    changeGraph({ ...graph, edges: [...edges, { ...connection, id: `${connection.source}-${connection.target}-${connection.targetHandle}` }] });
  }
  function settings(values) { changeGraph({ ...graph, nodes: graph.nodes.map((node) => node.id === selected ? { ...node, settings: { ...node.settings, ...values } } : node) }); }
  async function check(start = false) { const saved = await flush(); const response = await fetchJson(path(`drafts/${encodeURIComponent(saved.id)}/${start ? "start" : "validate"}`), send("POST", { revision: saved.revision })); if (response.validation) { setValidation(response.validation); const id = response.validation.errors?.[0]?.block_id; if (id) setSelected(id); } if (response.run) onStarted(response.run.id); }
  const flowNodes = graph.nodes.filter((node) => byType.has(node.type)).map((node) => ({ ...node, type: "workflow", style: { width: 260, height: Math.max(190, 122 + byType.get(node.type).inputs.length * 30) }, data: { label: node.label, definition: byType.get(node.type), stage: run?.stages?.find((stage) => stage.key === node.id) }, selected: selected === node.id }));
  const prepared = jobs.filter((job) => job.method === "dataset_prepare" && job.status === "completed");
  function fieldControl(field) {
    const value = current.settings?.[field.key] ?? field.default; const id = `wf-${current.id}-${field.key}`; const props = { id, className: "text-input", value, disabled: readOnly, onChange: (event) => settings({ [field.key]: field.type === "number" ? (event.target.value === "" ? "" : Number(event.target.value)) : event.target.value }) };
    let control;
    if (field.type === "gpus") {
      const obs = observations.find((o) => o.node_name === current.settings.node_name); const devices = obs?.gpu_telemetry?.devices || [];
      control = <fieldset className="wf-gpu-options"><legend className="sr-only">{field.label}</legend>{devices.map((gpu) => { const index = String(gpu.gpu_device); return <label key={index}><input type="checkbox" disabled={readOnly} checked={Array.isArray(value) && value.includes(index)} onChange={(event) => settings({ gpu_ids: event.target.checked ? [...value, index] : value.filter((i) => i !== index) })} />GPU {index} · {gpu.name || "NVIDIA"}<small>{gpu.free_vram_mb ?? "Unknown"} MiB free</small></label>; })}{!devices.length && <p className="list-detail">Select a node with GPU telemetry.</p>}</fieldset>;
    } else if (field.type === "node") control = <select {...props}><option value="">Select a node</option>{nodes.map((n) => <option key={n.value || n.node_name} value={n.value || n.node_name}>{n.label || n.node_name || n.value}</option>)}</select>;
    else if (field.type === "dataset") control = <select {...props}><option value="">Select a verified version</option>{prepared.map((job) => <option key={job.id} value={job.id}>{job.output_name || job.id}</option>)}</select>;
    else if (field.type === "select") control = <select {...props}>{field.options.map(([key, label]) => <option key={key} value={key}>{label}</option>)}</select>;
    else if (field.type === "model") control = <select {...props} onChange={(event) => { const m = models.find((item) => (item.id || item.path) === event.target.value); settings({ model_id: event.target.value, model_path: m?.path || "", node_name: m?.node_name || "" }); }}><option value="">Select a model</option>{models.map((m) => <option key={m.id || m.path} value={m.id || m.path}>{m.name || m.path}</option>)}</select>;
    else control = <input {...props} type={field.type === "number" ? "number" : "text"} step={field.type === "number" ? "any" : undefined} min={field.min} max={field.max} />;
    return <div className="wf-field" key={field.key}><div className="wf-field-title"><label htmlFor={id}>{field.label}</label><FieldHelp label={field.label}>{field.help}{field.options && <ul>{field.options.map(([key, label]) => <li key={key}>{label}</li>)}</ul>}</FieldHelp></div>{control}</div>;
  }
  async function recovery(action) { await fetchJson(path(`runs/${run.id}/blocks/${selected}/recover`), send("POST", { action })); setRun((await fetchJson(path(`runs/${run.id}/snapshot`))).run); }
  const report = currentStage?.job?.result || currentStage?.result;
  return <section className={`wf-workspace ${expanded ? "wf-expanded" : ""}`} aria-label="Training workflow">
    <header className="wf-header"><div><span className="section-label">Training plan</span><h3>{run ? run.output_name : "Build a training workflow"}</h3><p className="list-detail">Connect actions. Set limits. Follow the complete experiment.</p></div><div className="toolbar"><button type="button" className="ghost-button" aria-pressed={expanded} onClick={() => setExpanded(!expanded)}>{expanded ? "Exit expanded view" : "Expand editor"}</button><a className="ghost-button" href={`${publicPath("/")}?page=settings#email-heading`}>Email settings</a></div></header>
    {error && <div className="error-banner" role="alert">{error}<button type="button" className="ghost-button" onClick={() => setError("")}>Dismiss</button></div>}
    {!draft && <div className="wf-welcome"><span className="wf-emblem" aria-hidden="true">◇</span><h4>Start with a complete plan</h4><p>Select a template, then choose your model, dataset and nodes.</p><div className="toolbar"><button className="primary-button" disabled={!definitions.length || busy} type="button" onClick={() => act(() => create("speech"))}>Create speech workflow</button><button className="ghost-button" disabled={!definitions.length || busy} type="button" onClick={() => act(() => create("lora"))}>Create LoRA workflow</button></div></div>}
    {draft && <>
      <div className="wf-plan-settings">
        <div className="wf-field"><div className="wf-field-title"><label htmlFor="wf-name">Run name</label><FieldHelp label="Run name">A name for the whole experiment. All stages and attempts stay in one History entry.</FieldHelp></div><input id="wf-name" className="text-input" disabled={readOnly} value={draft.output_name || ""} onChange={(event) => update({ output_name: event.target.value })} /></div>
        <div className="wf-field"><div className="wf-field-title"><label htmlFor="wf-budget">Run budget · GPU-hours</label><FieldHelp label="Run budget">The total allowance across all nodes and attempts. One hour on two allocated GPUs uses two GPU-hours. Retrying a file transfer does not repeat compute.</FieldHelp></div><input id="wf-budget" className="text-input" type="number" min="0.001" step="any" disabled={readOnly} value={draft.gpu_budget_hours ?? run?.budget?.limit_hours ?? ""} onChange={(event) => update({ gpu_budget_hours: Number(event.target.value) })} /></div>
        {!readOnly && <div className="wf-field"><label htmlFor="wf-draft">Saved drafts</label><select id="wf-draft" className="text-input" value={draft.id} onChange={(event) => act(async () => { await flush(); accept((await fetchJson(path(`drafts/${event.target.value}`))).draft); })}>{drafts.map((d) => <option key={d.id} value={d.id}>{d.output_name || d.id}</option>)}</select></div>}
      </div>
      {run && <div className="wf-run-summary" role="status"><span className="tag">{statusText(run.status)}</span><span>{run.completed_stages} / {run.total_stages} stages</span><span>GPU-hours: {number(run.budget?.used_hours)} used · {number(run.budget?.reserved_hours)} reserved · {number(run.budget?.remaining_hours)} available</span></div>}
      <div className="wf-toolbar"><div className="toolbar"><button className={`ghost-button ${mode === "graph" ? "is-current" : ""}`} type="button" aria-pressed={mode === "graph"} onClick={() => setMode("graph")}>Graph</button><button className={`ghost-button ${mode === "list" ? "is-current" : ""}`} type="button" aria-pressed={mode === "list"} onClick={() => setMode("list")}>Steps</button>{!readOnly && <><button type="button" className="ghost-button" aria-expanded={catalog} onClick={() => setCatalog(!catalog)}>Add action</button><button type="button" className="ghost-button" onClick={() => changeGraph(arrangeWorkflow(graph))}>Arrange</button><button type="button" className="ghost-button" disabled={!past.length} onClick={() => { setFuture((items) => [copy(graph), ...items]); const prev = past.at(-1); setPast(past.slice(0, -1)); changeGraph(prev, false); }}>Undo</button><button type="button" className="ghost-button" disabled={!future.length} onClick={() => { setPast((items) => [...items, copy(graph)]); const next = future[0]; setFuture(future.slice(1)); changeGraph(next, false); }}>Redo</button></>}</div><span role="status">{readOnly ? "Fixed run revision" : saveState}</span></div>
      {catalog && !readOnly && <section className="wf-catalog" aria-label="Action catalogue"><label htmlFor="wf-search">Find an action</label><input id="wf-search" className="text-input" type="search" value={search} onChange={(event) => setSearch(event.target.value)} /><div>{definitions.filter((d) => `${d.label} ${d.description}`.toLowerCase().includes(search.toLowerCase())).map((d) => <button type="button" className="wf-catalog-action" key={d.type} onClick={() => { const id = `${d.type}-${crypto.randomUUID().slice(0, 8)}`; const added = { id, type: d.type, version: d.version, position: { x: 80, y: graph.nodes.length * 80 }, settings: Object.fromEntries(d.fields.map((f) => [f.key, copy(f.default)])) }; changeGraph({ ...graph, nodes: [...graph.nodes, added] }); setSelected(id); setCatalog(false); }}><strong>{d.label}</strong><span>{d.description}</span></button>)}</div></section>}
      <div className="wf-editor">
        {mode === "graph" ? <div className="wf-canvas"><ReactFlow nodes={flowNodes} edges={graph.edges} nodeTypes={nodeTypes} fitView fitViewOptions={{ minZoom: .65, maxZoom: .9, padding: .1 }} minZoom={.2} maxZoom={1.5} onNodeClick={(_, node) => setSelected(node.id)} onNodesChange={(changes) => { if (!readOnly && changes.some((c) => c.type === "position" || c.type === "remove")) { const next = applyNodeChanges(changes, flowNodes); changeGraph({ ...graph, nodes: graph.nodes.filter((node) => next.some((n) => n.id === node.id)).map((node) => ({ ...node, position: next.find((n) => n.id === node.id)?.position || node.position })) }, false); } }} onConnect={connect} nodesDraggable={!readOnly} nodesConnectable={!readOnly} deleteKeyCode={null}><Background gap={24} color="var(--grid)" /><Controls showInteractive={false} /></ReactFlow></div> : <ol className="wf-step-list">{graph.nodes.map((node, i) => { const state = run?.stages?.find((s) => s.key === node.id); return <li key={node.id}><button type="button" className={`wf-step ${selected === node.id ? "is-selected" : ""}`} aria-pressed={selected === node.id} onClick={() => setSelected(node.id)}><span className="wf-step-index">{i + 1}</span><span><strong>{node.label || byType.get(node.type)?.label}</strong><small>{byType.get(node.type)?.description}</small></span><span className="wf-status">{statusText(state?.status || "draft")}</span></button></li>; })}</ol>}
        <aside className="wf-inspector" aria-label="Selected action">
          {!current ? <p>Select an action to inspect its settings.</p> : <><div className="wf-inspector-heading"><div><span className="section-label">{current.type}</span><h4>{current.label || definition?.label}</h4></div>{!readOnly && <button className="ghost-button" type="button" aria-label="Remove selected action" onClick={() => { changeGraph({ nodes: graph.nodes.filter((n) => n.id !== selected), edges: graph.edges.filter((e) => e.source !== selected && e.target !== selected) }); setSelected(""); }}>×</button>}</div><p className="list-detail">{definition?.description}</p>
            {!!definition?.inputs.length && <fieldset className="wf-inputs"><legend>Connections</legend>{definition.inputs.map((port) => <div className="wf-field" key={port.key}><label htmlFor={`wf-port-${port.key}`}>{port.key.replaceAll("_", " ")}{port.required ? "" : " · optional"}</label><select className="text-input" id={`wf-port-${port.key}`} disabled={readOnly} value={graph.edges.find((e) => e.target === selected && e.targetHandle === port.key)?.source || ""} onChange={(event) => { if (event.target.value) connect({ source: event.target.value, target: selected, targetHandle: port.key, sourceHandle: "output" }); else changeGraph({ ...graph, edges: graph.edges.filter((e) => e.target !== selected || e.targetHandle !== port.key) }); }}><option value="">Choose an output</option>{graph.nodes.filter((n) => n.id !== selected && byType.get(n.type)?.output === port.type).map((n) => <option key={n.id} value={n.id}>{n.label || byType.get(n.type)?.label} · {n.id}</option>)}</select></div>)}</fieldset>}
            {definition?.fields.map(fieldControl)}
            {currentStage?.error_message && <p className="training-error" role="alert">{currentStage.error_message}</p>}
            {currentStage && ["failed", "stopped"].includes(currentStage.status) && <div className="wf-recovery"><h5>Recover this action</h5>{report?.storage_publication?.status === "failed" && <button className="primary-button" type="button" disabled={busy} onClick={() => act(() => recovery("retry_transfer"))}>Retry file transfer</button>}{report?.checkpoints?.some((c) => c.resumable) && <button className="ghost-button" type="button" disabled={busy} onClick={() => act(() => recovery("resume_checkpoint"))}>Resume checkpoint</button>}<button className="ghost-button" type="button" disabled={busy} onClick={() => act(() => recovery("new_attempt"))}>Start a new attempt</button><p className="list-detail">A new attempt uses the remaining run budget.</p></div>}
            {report && <section className="wf-result"><h5>Action result</h5>{report.goal && <p>{report.goal.passed ? "Goal met" : "Goal not met"}: {report.goal.actual} / {report.goal.target}</p>}{report.storage_publication && <p>Storage: {report.storage_publication.node_name} · {report.storage_publication.status}</p>}{report.model_path && <p className="wf-path">Model: {report.model_path}</p>}{report.comparison && <dl><dt>Candidate</dt><dd>{report.comparison.candidate}</dd><dt>Baseline</dt><dd>{report.comparison.baseline}</dd></dl>}<details><summary>Technical details</summary><pre>{JSON.stringify(report, null, 2)}</pre></details></section>}
          </>}
        </aside>
      </div>
      {validation && <section className="wf-validation" role={validation.ok ? "status" : "alert"}><strong>{validation.ok ? "Plan checks passed" : "Resolve these checks"}</strong>{validation.errors?.map((e, i) => <p key={i}>{e.block_id ? `${e.block_id}: ` : ""}{e.message}</p>)}</section>}
      <footer className="wf-footer">{!readOnly ? <><button type="button" className="ghost-button" disabled={busy} onClick={() => act(() => flush())}>Save draft</button><button type="button" className="ghost-button" disabled={busy} onClick={() => act(() => check())}>Check plan</button><button type="button" className="primary-button" disabled={busy} onClick={() => act(() => check(true))}>{busy ? "Working…" : "Start workflow"}</button><button type="button" className="ghost-button" disabled={busy} onClick={() => act(() => create("speech"))}>New draft</button></> : <><button type="button" className="ghost-button" disabled={busy || !["queued", "running", "stopping"].includes(run.status)} onClick={() => act(() => fetchJson(path(`runs/${run.id}/stop`), send("POST", {})))}>Stop and save</button><button type="button" className="ghost-button" onClick={() => { const blob = new Blob([JSON.stringify(run, null, 2)], { type: "application/json" }); const url = URL.createObjectURL(blob); const anchor = document.createElement("a"); anchor.href = url; anchor.download = `${run.id}-report.json`; anchor.click(); URL.revokeObjectURL(url); }}>Export report</button><label className="wf-email-choice"><input type="checkbox" checked={run.notifications?.enabled ?? true} onChange={(event) => act(async () => { const enabled = event.target.checked; await fetchJson(path(`runs/${run.id}/notifications`), send("PUT", { ...run.notifications, enabled })); setRun({ ...run, notifications: { ...run.notifications, enabled } }); })} />Email run events</label></>}</footer>
    </>}
  </section>;
}
