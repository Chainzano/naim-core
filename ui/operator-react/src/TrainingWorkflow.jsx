import { withResources } from "./trainingParameterResources.js";
import TrainingRecoverySource, { TrainingExecutorVersion, TrainingAttemptSource, recoverySourceKey } from "./TrainingRecoverySource.jsx";
import { createPortal } from "react-dom";
import React, { useEffect, useId, useMemo, useRef, useState } from "react";
import { cudaTrainingNodes } from "./trainingNodeResources.js";
import { ReactFlow, Background, Controls, Handle, Position, applyNodeChanges } from "@xyflow/react";
import "@xyflow/react/dist/style.css";
import "./trainingWorkflow.css";
import { workflowDatasetSplits } from "./trainingDatasetResources.js";
import { TrainingValues } from "./TrainingValues.jsx";
import { ModelAcceptance } from "./ModelAcceptance.jsx";
import { TrainingBudgetSelector, TrainingBudgetSummary } from "./TrainingBudget.jsx";
import TrainingStorage from "./TrainingStorage.jsx";
import TrainingEstimate from "./TrainingEstimate.jsx";
import TrainingArtifactResults, { workflowOutputsWithResults } from "./TrainingArtifactResults.jsx";
import TrainingModelReport from "./TrainingModelReport.jsx";
import { Chart, MixtureSummary, RunActivity, RunProgress } from "./TrainingWorkspace.jsx";
import { publicPath } from "./publicPath.js";
import { workflowBlockKind, workflowBlockKinds, workflowConnectionType, workflowDataTypes, workflowOutputs, workflowPortType, workflowTypeColor } from "./trainingWorkflowTypes.js";
import { WorkflowFieldType, WorkflowLegend, WorkflowStatus, WorkflowType } from "./WorkflowTypes.jsx";

export { workflowOutputs } from "./trainingWorkflowTypes.js";

const TrainingPlanGenerator = React.lazy(() => import("./TrainingPlanGenerator.jsx"));
const TrainingExecutors = React.lazy(() => import("./TrainingExecutors.jsx"));
const ExecutorParameters = React.lazy(() => import("./ExecutorParameters.jsx"));

const send = (method, body) => ({ method, headers: { "Content-Type": "application/json" }, body: JSON.stringify(body) });
const copy = (value) => JSON.parse(JSON.stringify(value));
const statusText = (value = "pending") => value.replaceAll("_", " ");
const number = (value) => Number.isFinite(value) ? value.toFixed(3) : "—";
const inputLabel = (port) => port.label || port.key.replaceAll("_", " ");
const acceptsOutput = (port, output) => Boolean(port && output &&
  (port.key === "after" || output === "artifact" || port.type === "artifact" || (port.accepts || [port.type]).includes(output)));

function MultipleInputConnections({ port, graph, selected, byType, readOnly, connect, changeGraph }) {
  const choices = graph.nodes.filter(node => node.id !== selected).flatMap(node =>
    workflowOutputs(byType.get(node.type)).filter(output => acceptsOutput(port, output.type)).map(output => ({ node, output })));
  return <div className="wf-input-choices" role="group" aria-label={`${inputLabel(port)} connections`}>
    <p className="list-detail">Select each output to connect. All selected outputs must finish before this action starts.</p>
    {!choices.length && <p className="list-detail">Add a source or saved artifact block to connect its output.</p>}
    {choices.map(({ node, output }) => {
      const matches = edge => edge.target === selected && edge.targetHandle === port.key && edge.source === node.id && (edge.sourceHandle || "output") === output.key;
      return <label className="wf-input-choice" key={`${node.id}:${output.key}`}><input type="checkbox" disabled={readOnly}
        checked={graph.edges.some(matches)} onChange={event => event.target.checked
          ? connect({ source: node.id, sourceHandle: output.key, target: selected, targetHandle: port.key })
          : changeGraph({ ...graph, edges: graph.edges.filter(edge => !matches(edge)) })} />
        <span>{node.label || byType.get(node.type)?.label}<small>{output.label || output.type}</small></span>
      </label>;
    })}
  </div>;
}

function readRunView(runId) {
  try {
    const saved = JSON.parse(window.sessionStorage.getItem(`naim.training.view.${runId}`));
    const position = value => Number.isFinite(value?.x) && Number.isFinite(value?.y);
    const positions = Object.fromEntries(Object.entries(saved?.positions || {}).filter(([, value]) => position(value)));
    const viewport = position(saved?.viewport) && saved.viewport.zoom >= .1 && saved.viewport.zoom <= 1.5 ? saved.viewport : undefined;
    return { positions, viewport };
  } catch { return { positions: {} }; }
}

export function FieldHelp({ label, children }) {
  const id = useId(); const [open, setOpen] = useState(false); const trigger = useRef(null); const box = useRef(null);
  useEffect(() => {
    if (!open) return;
    box.current?.focus();
    const close = (event) => { if (event.key === "Escape" && (box.current?.contains(document.activeElement) || document.activeElement === trigger.current)) { event.stopPropagation(); event.preventDefault(); setOpen(false); trigger.current?.focus(); } };
    const outside = (event) => { if (!box.current?.contains(event.target) && !trigger.current?.contains(event.target)) setOpen(false); };
    document.addEventListener("keydown", close); document.addEventListener("pointerdown", outside);
    return () => { document.removeEventListener("keydown", close); document.removeEventListener("pointerdown", outside); };
  }, [open]);
  return <span className="wf-help"><button ref={trigger} className="wf-help-trigger" type="button" aria-label={`Explain ${label}`} aria-expanded={open} aria-controls={id} onClick={() => setOpen(!open)}>?</button>
    {open && createPortal(<span ref={box} id={id} style={{ position: "fixed", width: Math.min(290, window.innerWidth - 32), left: Math.max(16, Math.min(window.innerWidth - 306, (trigger.current?.getBoundingClientRect().right || 306) - 290)), top: Math.max(16, Math.min(window.innerHeight - 330, (trigger.current?.getBoundingClientRect().bottom || 0) + 8)) }} className="wf-help-popup" role="dialog" aria-label={`${label} explanation`} tabIndex={-1}>
      <strong>{label}</strong><span>{children}</span><button type="button" className="ghost-button" onClick={() => { setOpen(false); trigger.current?.focus(); }}>Close explanation</button>
    </span>, trigger.current?.closest("dialog") || document.body)}</span>;
}

function WorkflowNode({ data, selected, isConnectable }) {
  const { definition, stage, label, inputTypes } = data;
  const kind = workflowBlockKind(definition); const item = workflowBlockKinds[kind];
  return <div className={`wf-node wf-node-${stage?.status || "draft"} ${selected ? "is-selected" : ""}`} data-kind={kind} style={{ "--wf-block-color": workflowTypeColor(item.tone) }}>
    <div className="wf-node-title"><span className="wf-node-mark" aria-hidden="true">{item.symbol}</span><strong>{label || definition.label}</strong></div>
    <div className="wf-node-meta"><span className="wf-node-kind">{item.label}</span><WorkflowStatus status={stage?.status} /></div>
    <p>{definition.description}</p>
    <div className="wf-node-ports">
      {definition.inputs.map(port => {
        const type = inputTypes?.[port.key] || workflowPortType(port);
        return <div className="wf-port-row" key={port.key} data-port={port.key} style={{ "--wf-type-color": workflowTypeColor(type) }}>
          <Handle type="target" position={Position.Left} id={port.key} isConnectable={isConnectable} title={`${inputLabel(port)} · ${workflowDataTypes[type].label}`} />
          <span>{inputLabel(port)}{port.required ? "" : " · optional"}</span><WorkflowType type={type} />
        </div>;
      })}
      {workflowOutputs(definition).map(port => {
        const type = workflowPortType(port);
        return <div className="wf-port-row wf-output-row" key={port.key} data-port={port.key} style={{ "--wf-type-color": workflowTypeColor(type) }}>
          <span>{port.label || "Output"}</span><WorkflowType type={type} /><Handle type="source" position={Position.Right} id={port.key} isConnectable={isConnectable} title={`${port.label || "Output"} · ${workflowDataTypes[type].label}`} />
        </div>;
      })}
    </div>
    {stage?.job && !stage.recovery_pending && stage.status !== "completed" && <small>{stage.job.phase}{stage.job.latest_metrics?.step != null ? ` · step ${stage.job.latest_metrics.step}` : ""}</small>}
  </div>;
}
const nodeTypes = { workflow: WorkflowNode };

export function arrangeWorkflow(graph, measuredNodes = []) {
  const heights = new Map(measuredNodes.map(node => [node.id, node.measured?.height]));
  const depth = new Map(); const pending = [...graph.nodes]; let pass = 0;
  while (pending.length && pass++ <= graph.nodes.length) {
    for (let i = pending.length - 1; i >= 0; i--) {
      const node = pending[i]; const parents = graph.edges.filter((e) => e.target === node.id).map((e) => e.source);
      if (parents.every((id) => depth.has(id))) { depth.set(node.id, parents.length ? Math.max(...parents.map((id) => depth.get(id))) + 1 : 0); pending.splice(i, 1); }
    }
  }
  const rows = new Map();
  return { ...graph, nodes: graph.nodes.map((node) => { const column = depth.get(node.id) || 0; const y = rows.get(column) || 0; rows.set(column, y + (heights.get(node.id) || 232) + 48); return { ...node, position: { x: column * 330, y } }; }) };
}

export function workflowTemplate(kind, definitions) {
  if (kind === "empty") return { nodes: [], edges: [] };
  const create = (id, type, values = {}) => ({ id, type, version: 1, settings: { ...Object.fromEntries(definitions.find((b) => b.type === type).fields.map((f) => [f.key, copy(f.default)])), ...values }, position: { x: 0, y: 0 } });
  const edge = (source, target, targetHandle) => ({ id: `${source}-${target}-${targetHandle}`, source, target, targetHandle, sourceHandle: "output" });
  const nodes = [create("model", "model"), create("dataset", "dataset"), create("inputs", "verify"), create("training", "train", { method: kind === "speech" ? "ctc_head" : "sft_lora" })];
  const edges = [edge("model", "training", "model"), edge("dataset", "inputs", "dataset"), edge("inputs", "training", "dataset")];
  if (kind === "speech") {
    nodes.push(create("evaluation", "evaluate"), create("save", "publish"));
    edges.push(edge("training", "evaluation", "model"), edge("inputs", "evaluation", "dataset"), edge("training", "save", "model"), edge("evaluation", "save", "check"));
  } else { nodes.push(create("evaluation", "evaluate", { method: "sft_evaluate" }), create("save", "publish")); edges.push(edge("training", "evaluation", "model"), edge("inputs", "evaluation", "dataset"), edge("training", "save", "model"), edge("evaluation", "save", "check")); }
  return arrangeWorkflow({ nodes, edges });
}

function WorkflowActivity({ jobId, fetchJson, path }) {
  const [state, setState] = useState(null); const [error, setError] = useState("");
  useEffect(() => {
    let active = true; let pending = false; setState(null);
    const poll = async () => {
      if (pending) return; pending = true;
      try {
        const root = `jobs/${encodeURIComponent(jobId)}`;
        const [job, metrics, logs, events] = await Promise.all([fetchJson(path(root)), fetchJson(path(`${root}/metrics?mode=sample&limit=300`)), fetchJson(path(`${root}/logs?mode=tail&limit=100`)), fetchJson(path(`${root}/events?mode=tail&limit=100`))]);
        if (active) { setState({ job: job.job, metrics: metrics.events.map((e) => ({ ...e.payload, sequence: e.sequence })), logs: logs.events.map((e) => ({ ...e.payload, sequence: e.sequence })), events: events.events.map((e) => ({ ...e.payload, sequence: e.sequence })) }); setError(""); }
      } catch (e) { if (active) setError(e.message); } finally { pending = false; }
    };
    poll(); const timer = setInterval(poll, 5000); return () => { active = false; clearInterval(timer); };
  }, [jobId, fetchJson, path]);
  if (!state) return <p role="status">{error || "Loading current activity…"}</p>;
  const metrics = state.metrics.map((row) => Object.fromEntries(Object.entries(row).map(([key, value]) => [key.replaceAll(".", "_"), value])));
  const operation = state.job.training_config?.executor_manifest?.operations?.find(item => item.id === state.job.training_config?.executor_operation);
  const declared = new Map((operation?.metrics || []).map(metric => [metric.key.replaceAll(".", "_"), metric]));
  const available = new Set(metrics.flatMap(row => Object.keys(row).filter(key => declared.has(key) || key === "loss" || key === "eval_loss" || /wer$|cer$/.test(key))));
  const config = state.job.training_config || {};
  const priority = ["loss", "eval_loss", `eval_${String(config.selection_metric || "wer").replace(/^eval_/, "")}`, ...Object.keys(config.selection_constraints || {}), ...(Array.isArray(config.selection_baseline_constraints) ? config.selection_baseline_constraints : [])].map(key => String(key).replaceAll(".", "_"));
  const names = [...new Set([...priority, ...available])].filter(key => available.has(key)).slice(0, 8);
  return <section className="wf-live-details" aria-label="Selected action progress"><h4>Current action</h4><p className="list-detail">Worker connection: {state.job.connection?.state || "unknown"} · Execution: {statusText(state.job.status)}</p>{error && <p role="alert">{error}</p>}{state.job.phase === "starting" && state.job.training_config?.dataset_artifact && <p role="status" className="list-detail">The worker checks local dataset archives before this action starts. This can take several minutes. GPUs are not allocated for this check.</p>}<RunProgress job={state.job} metrics={metrics} stage />{["ctc_head", "ctc_lora"].includes(state.job.method) && <MixtureSummary job={state.job} metrics={metrics} events={state.events} />}<div className="wf-metric-charts">{names.map((key) => <Chart key={key} metric={key} data={metrics} title={declared.get(key)?.label || (key === "loss" ? "Training loss" : key === "eval_loss" ? "Evaluation loss" : key.replace(/^eval_/, "").replaceAll("_", " "))} />)}</div><RunActivity {...state} metrics={metrics} /></section>;
}

export function WorkflowResults({ run }) {
  const stages = run.stages || []; const published = stages.map((s) => s.result).filter((r) => r?.library_run_id);
  const outputs = workflowOutputsWithResults(run);
  const checks = outputs.filter(({ value }) => value.kind === "report" && ["accepted", "experimental"].includes(value.status));
  const models = published.length ? published : outputs.filter(({ value }) => value.kind === "model" && value.profile_only !== undefined).map(({ value }) => value);
  const profileOnly = models.length > 0 && models.every(value => value.profile_only === true);
  const actionType = stage => run.graph?.nodes?.find(node => node.id === stage.key)?.type;
  const goals = stages.filter(stage => stage.result?.goal && ["condition", "select_model"].includes(actionType(stage)));
  const evaluations = stages.filter(stage => stage.result?.evaluation && ["evaluate", "device", "calibrate"].includes(actionType(stage)));
  let summary = "No separate quality targets were declared for this experiment.";
  if (goals.length) summary = goals.every(stage => stage.result.goal.passed) ? "All declared quality goals were met." : "One or more quality goals were not met.";
  if (checks.length) summary = checks.every(({ value }) => value.passed) && goals.every(stage => stage.result.goal.passed) ? "All declared acceptance checks passed." : "One or more acceptance checks did not pass.";
  if (profileOnly && run.status === "completed") summary = "Resource profile completed. Saved models are experimental and excluded from automatic selection.";
  return <section className="wf-final-results" aria-label="Experiment results"><div className="card-row"><h4>Experiment results</h4><span className="tag">Execution {statusText(run.status)}</span></div>
    <p>{summary}</p>
    <TrainingArtifactResults outputs={outputs} />
    {stages.filter(stage => actionType(stage) === "select_result" && stage.result?.trial_selection?.baseline).map(stage => <p key={stage.key}>The initial reader was kept. The measured trials did not improve its eligible development score.</p>)}
    {published.map((artifact, i) => <article className="list-card" key={i}><strong>{artifact.library_name}</strong><ModelAcceptance acceptance={artifact.acceptance} /><p className="list-detail">Storage: {artifact.storage_publication?.node_name} · {artifact.storage_publication?.status}</p><p className="wf-path">{artifact.model_path}</p><a href={`${publicPath("/")}?page=models`}>Open Model Library</a></article>)}
    {goals.map((s) => <p key={s.key}>{s.label}: <strong>{s.result.goal.passed ? "Met" : "Not met"}</strong> · {s.result.goal.actual} / target {s.result.goal.target}</p>)}
    {stages.filter(stage => stage.result?.checkpoint_comparison).map(stage => {
      const comparison = stage.result.checkpoint_comparison;
      return <details className="wf-checkpoint-results" key={stage.key}><summary>{stage.label} · {comparison.count} candidates · selected {comparison.selected_step == null ? "exported reader" : `step ${comparison.selected_step}`}</summary>
        <div className="training-table-wrap"><table><caption>Reader candidates after development calibration</caption><thead><tr><th>Checkpoint</th><th>Development WER</th><th>Quality limits</th></tr></thead><tbody>{comparison.candidates?.map(candidate => <tr key={candidate.label}><th scope="row">{candidate.step == null ? "Exported reader" : `Step ${candidate.step}`}</th><td>{Number.isFinite(candidate.hard_wer) ? `${(candidate.hard_wer * 100).toFixed(3)}%` : "—"}</td><td>{candidate.eligible ? "Passed" : "Not met"}</td></tr>)}</tbody></table></div>
      </details>;
    })}
    {evaluations.length > 0 && <div className="training-table-wrap"><table><caption>Measured quality and device results</caption><thead><tr><th>Action</th><th>Dataset / language</th><th>WER</th><th>CER</th><th>Loss</th><th>Median time</th><th>Node</th></tr></thead><tbody>{evaluations.flatMap((s) => {
      const evaluation = s.result.evaluation; const rows = evaluation.languages ? Object.entries(evaluation.languages) : evaluation.subsets ? Object.entries(evaluation.subsets) : [["Aggregate", evaluation]];
      return rows.map(([language, values]) => <tr key={`${s.key}-${language}`}><th scope="row">{s.label}</th><td>{language} · {s.result.split || "validation"}</td><td>{Number.isFinite(values.wer ?? values.hard_wer) ? `${((values.wer ?? values.hard_wer) * 100).toFixed(2)}%` : "—"}</td><td>{Number.isFinite(values.cer) ? `${(values.cer * 100).toFixed(2)}%` : "—"}</td><td>{number(values.loss)}</td><td>{Number.isFinite(values.latency_p50_seconds) ? `${values.latency_p50_seconds.toFixed(3)} s` : "—"}</td><td>{s.result.node_name || s.job?.node_name || "—"}</td></tr>);
    })}</tbody></table></div>}
    <dl className="training-run-stats"><div><dt>Total GPU-hours</dt><dd>{number(run.budget?.used_hours)} / {run.budget?.limit_hours}</dd></div>{stages.filter((s) => s.result?.model_selection).map((s) => <div key={s.key}><dt>{s.label} · selected checkpoint</dt><dd>{s.result.model_selection.selected_step ?? s.result.model_selection.checkpoint ?? "Reported by trainer"}</dd></div>)}</dl>
  </section>;
}

export default function TrainingWorkflow({ canManage = true, canRegister = false, fetchJson, path, nodes = [], models = [], jobs = [], observations = [], runId = "", initialRun = null, onReady, onStarted }) {
  const instanceId = useId().replaceAll(":", "");
  const fieldId = key => `${instanceId}-${key}`;
  const [showExecutors, setShowExecutors] = useState(false);
  const [resources, setResources] = useState({ datasets: [], models: [] });
  const [definitions, setDefinitions] = useState(() => initialRun?.catalogue?.blocks || []); const [draft, setDraft] = useState(() => initialRun ? { graph: initialRun.graph, output_name: initialRun.output_name } : null); const [drafts, setDrafts] = useState([]);
  const [followActive, setFollowActive] = useState(true);
  const [updatePendingRuntime, setUpdatePendingRuntime] = useState(false);
  const [updatePendingExecutor, setUpdatePendingExecutor] = useState(false);
  const [selected, setSelected] = useState(() => initialRun?.stages?.find(stage => ["queued", "running", "stopping"].includes(stage.status) && (stage.job_id || stage.job?.id))?.key || initialRun?.stages?.[0]?.key || ""); const [mode, setMode] = useState(() => window.matchMedia("(max-width: 800px)").matches ? "list" : "graph");
  const [catalog, setCatalog] = useState(false); const [search, setSearch] = useState(""); const [error, setError] = useState("");
  const [snapshotError, setSnapshotError] = useState("");
  const [saveState, setSaveState] = useState("Saved"); const [validation, setValidation] = useState(null); const [busy, setBusy] = useState(false);
  const [recoverySettings, setRecoverySettings] = useState({});
  const [recoverySources, setRecoverySources] = useState({});
  const [recoveryExecutors, setRecoveryExecutors] = useState({});
  const [recoveryBudget, setRecoveryBudget] = useState(null);
  const [budgetBusy, setBudgetBusy] = useState(false);
  const [estimate, setEstimate] = useState(null);
  useEffect(() => { setRecoverySettings({}); setRecoverySources({}); setRecoveryExecutors({}); setRecoveryBudget(null); }, [runId]);
  const [run, setRun] = useState(initialRun); const [expanded, setExpanded] = useState(false); const [past, setPast] = useState([]); const [future, setFuture] = useState([]);
  useEffect(() => {
    if (!run?.id || !onReady) return;
    const frame = requestAnimationFrame(onReady);
    return () => cancelAnimationFrame(frame);
  }, [run?.id, onReady]);
  const nodeMeasurements = useRef(new Map());
  const [, refreshMeasurements] = useState(0);
  const measurementFrame = useRef(0);
  useEffect(() => {
    nodeMeasurements.current.clear();
    return () => { cancelAnimationFrame(measurementFrame.current); measurementFrame.current = 0; nodeMeasurements.current.clear(); };
  }, [runId]);
  const [runView, setRunView] = useState(() => readRunView(runId));
  useEffect(() => {
    if (!runId) return;
    try { window.sessionStorage.setItem(`naim.training.view.${runId}`, JSON.stringify(runView)); } catch { /* The view still works when browser storage is unavailable. */ }
  }, [runId, runView]);
  const [expandedReady, setExpandedReady] = useState(false);
  const actionPanel = useRef(null); const actionHeading = useRef(null); const actionList = useRef(null);
  function chooseAction(id) {
    const trigger = document.activeElement;
    setSelected(id); if (runId) setFollowActive(false);
    if (window.matchMedia("(max-width: 800px)").matches) requestAnimationFrame(() => {
      if (document.activeElement !== trigger && document.activeElement !== document.body) return;
      actionPanel.current?.scrollIntoView({ block: "start" });
      actionHeading.current?.focus({ preventScroll: true });
    });
  }
  function backToActions() {
    const target = actionList.current?.querySelector(".wf-step.is-selected");
    target?.scrollIntoView({ block: "center" }); target?.focus({ preventScroll: true });
  }
  const dialog = useRef(null); const expandButton = useRef(null); const flowInstance = useRef(null);
  useEffect(() => { if (!expanded) return; if (dialog.current && !dialog.current.open) dialog.current.showModal(); setExpandedReady(true); return () => { setExpandedReady(false); if (dialog.current?.open) dialog.current.close(); requestAnimationFrame(() => expandButton.current?.focus()); }; }, [expanded]);
  const invalidFields = useRef(new Map());
  const parameterDrafts = useRef(new Map());
  const latest = useRef(null); const revision = useRef(0); const savedEdit = useRef(0); const edits = useRef(0); const saving = useRef(null); const alive = useRef(true); const timer = useRef(null);
  const graph = draft?.graph || { nodes: [], edges: [] }; const readOnly = Boolean(runId || run);
  const outputStorage = run?.storage_node || draft?.storage_node || "";
  const stepNodes = useMemo(() => arrangeWorkflow(graph).nodes.sort((a, b) => a.position.x - b.position.x || a.position.y - b.position.y), [graph]);
  const byType = useMemo(() => new Map(definitions.map((item) => [item.type, item])), [definitions]);
  const savedCurrent = graph.nodes.find((node) => node.id === selected);
  const currentStage = run?.stages?.find((stage) => stage.key === selected);
  const canRecover = canManage && !currentStage?.recovery_pending && ["failed", "stopped", "awaiting_budget"].includes(currentStage?.status);
  const searched = graph.edges.some(edge => edge.target === selected && edge.targetHandle === "parameters");
  const recoverySource = currentStage?.recovery_options?.find(option => option.compatible &&
    recoverySourceKey(option) === recoverySources[selected]);
  const completeState = canRecover && recoverySource?.mode === "full_state";
  const recorded = currentStage?.job?.training_config;
  const resolvedSettings = searched && recorded ? Object.fromEntries(Object.keys(savedCurrent?.settings || {}).filter(key => key in recorded && !["gpu_ids", "max_minutes", "node_name", "method"].includes(key)).map(key => [key, recorded[key]])) : {};
  if (readOnly && recorded?.executor_parameters && !currentStage?.recovery_pending) resolvedSettings.parameters = recorded.executor_parameters;
  if (completeState) resolvedSettings.parameters = recoverySource.parameters;
  if (currentStage?.recovery_pending && currentStage.recovery_input?.mode === "full_state") resolvedSettings.parameters = currentStage.recovery_input.parameters;
  const current = savedCurrent && { ...savedCurrent, settings: { ...savedCurrent.settings, ...(readOnly ? resolvedSettings : {}), ...(canRecover ? recoverySettings[selected] : {}) } };
  const usesLegacyRuntime = current && !current.type.startsWith("runtime.") && !["release_workspaces", "model_report"].includes(current.type);
  const executorDigest = recoveryExecutors[selected] || "";
  const executorUpdate = currentStage?.executor_versions?.find(option => option.compatible && !option.original && option.sha256 === recoveryExecutors[selected]);
  const recordedExecutor = currentStage?.executor_versions?.find(option => option.original);
  useEffect(() => { setUpdatePendingExecutor(false); }, [selected, completeState]);
  const definition = current && ((canRecover ? (completeState && recoverySource?.executor?.definition) || executorUpdate?.definition || recordedExecutor?.definition : currentStage?.execution_definition) || byType.get(current.type));
  function accept(value) { invalidFields.current.clear(); parameterDrafts.current.clear(); latest.current = value; revision.current = value.revision; savedEdit.current = edits.current; setDraft(value); nodeMeasurements.current.clear(); setSaveState("Saved"); setEstimate(null); setSelected(value.graph.nodes[0]?.id || ""); setPast([]); setFuture([]); }
  useEffect(() => {
    alive.current = true; let active = true;
    const controller = new AbortController();
    const load = (endpoint, apply) => fetchJson(path(endpoint), { signal: controller.signal })
      .then(value => { if (active) apply(value); }).catch(e => { if (active) setError(e.message); });
    if (!runId || !initialRun?.catalogue?.blocks) void load("blocks", value => setDefinitions(value.blocks));
    if (!runId) {
      void load("drafts", value => setDrafts(value.drafts || []));
      void load("resources", value => setResources({ datasets: [], models: [], artifacts: [], ...value }));
    }
    return () => { active = false; controller.abort(); alive.current = false; clearTimeout(timer.current); if (latest.current && savedEdit.current !== edits.current) void flush().catch(() => {}); };
  }, [fetchJson, path, runId]);
  useEffect(() => {
    if (!runId || !canRecover) return;
    let active = true;
    const controller = new AbortController();
    fetchJson(path("resources"), { signal: controller.signal }).then(value => {
      if (active) setResources({ datasets: [], models: [], artifacts: [], ...value });
    }).catch(e => { if (active) setError(e.message); });
    return () => { active = false; controller.abort(); };
  }, [runId, canRecover, fetchJson, path]);
  useEffect(() => {
    if (!runId) return;
    let active = true;
    let pending = false;
    const controller = new AbortController();
    const poll = async () => {
      if (!active || pending) return;
      pending = true;
      try {
        const response = await fetchJson(path(`runs/${encodeURIComponent(runId)}/snapshot`), { signal: controller.signal });
        if (!active) return;
        setRun(response.run);
        setSnapshotError("");
        if (response.run.catalogue?.blocks) setDefinitions(response.run.catalogue.blocks);
        setDraft({ graph: response.run.graph, output_name: response.run.output_name });
        setSelected((current) => (followActive && response.run.stages.find(stage => ["queued", "running", "stopping"].includes(stage.status) && (stage.job_id || stage.job?.id))?.key) || current || response.run.stages[0]?.key || "");
      } catch (e) {
        if (active) setSnapshotError(e.message);
      } finally {
        pending = false;
      }
    };
    if (!initialRun) void poll();
    const interval = setInterval(poll, 5000);
    return () => { active = false; clearInterval(interval); controller.abort(); };
  }, [runId, fetchJson, path, followActive]);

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
  function update(values) { const value = { ...latest.current, ...values }; latest.current = value; edits.current++; setDraft(value); setSaveState("Unsaved changes"); setValidation(null); setEstimate(null); clearTimeout(timer.current); timer.current = setTimeout(() => flush().catch((e) => setError(e.message)), 600); }
  function changeGraph(value, remember = true) { if (readOnly) return; if (remember) { setPast((items) => [...items.slice(-39), copy(graph)]); setFuture([]); } update({ graph: value }); }
  async function act(action) { setBusy(true); setError(""); try { await action(); } catch (e) { setError(e.message); } finally { setBusy(false); } }
  async function create(kind) { await flush(); const response = await fetchJson(path("drafts"), send("POST", { output_name: kind === "empty" ? "New experiment" : kind === "speech" ? "Speech training" : "LoRA training", gpu_budget_hours: kind === "empty" ? 0 : 2, graph: workflowTemplate(kind, definitions) })); accept(response.draft); setDrafts((items) => [response.draft, ...items]); }
  function connect(connection) {
    const source = graph.nodes.find((node) => node.id === connection.source); const target = graph.nodes.find((node) => node.id === connection.target);
    const port = byType.get(target?.type)?.inputs.find((item) => item.key === connection.targetHandle);
    if (!source || source.id === target.id || !acceptsOutput(port, workflowOutputs(byType.get(source.type)).find(output => output.key === (connection.sourceHandle || "output"))?.type)) { setError("Connect a matching output to this input."); return; }
    const edges = graph.edges.filter((e) => e.target !== connection.target || e.targetHandle !== connection.targetHandle ||
      (port.multiple && (e.source !== connection.source || (e.sourceHandle || "output") !== (connection.sourceHandle || "output"))));
    const reaches = (id, visited = new Set()) => { if (id === source.id) return true; if (visited.has(id)) return false; visited.add(id); return edges.filter((e) => e.source === id).some((e) => reaches(e.target, visited)); };
    if (reaches(target.id)) { setError("This connection creates a cycle. Connect an earlier output instead."); return; }
    changeGraph({ ...graph, edges: [...edges, { ...connection, id: `${connection.source}-${connection.sourceHandle || "output"}-${connection.target}-${connection.targetHandle}` }] });
  }
  function arrangeGraph() {
    const instance = flowInstance.current;
    const measured = instance?.getNodes().map(node => ({
      id: node.id, measured: instance.getInternalNode(node.id)?.measured,
    })) || [];
    const arranged = arrangeWorkflow(graph, measured);
    if (readOnly) setRunView(view => ({ ...view, positions: Object.fromEntries(arranged.nodes.map(node => [node.id, node.position])) }));
    else changeGraph(arranged);
  }
  function settings(values) {
    if (readOnly) {
      if (canRecover) setRecoverySettings(previous => ({ ...previous, [selected]: { ...previous[selected], ...values } }));
      return;
    }
    changeGraph({ ...graph, nodes: graph.nodes.map((node) => node.id === selected ? { ...node, settings: { ...node.settings, ...values } } : node) });
  }
  async function check(start = false) { const invalid = [...invalidFields.current.values()].find(id => graph.nodes.some(node => node.id === id)); if (invalid) { chooseAction(invalid); throw new Error("Correct the marked parameter fields before checking or starting this plan."); } const saved = await flush(); const response = await fetchJson(path(`drafts/${encodeURIComponent(saved.id)}/${start ? "start" : "validate"}`), send("POST", { revision: saved.revision })); if (response.validation) { setValidation(response.validation); const id = response.validation.errors?.[0]?.block_id; if (id) setSelected(id); } if (response.run) onStarted(response.run.id); }
  const nodesById = new Map(graph.nodes.map(node => [node.id, node]));
  const incomingTypes = node => Object.fromEntries(graph.edges.filter(edge => edge.target === node.id).map(edge => [edge.targetHandle, workflowConnectionType(edge, nodesById, byType)]));
  const flowNodes = graph.nodes.filter((node) => byType.has(node.type)).map((node) => ({ ...node, measured: nodeMeasurements.current.get(node.id), position: readOnly ? runView.positions[node.id] || node.position : node.position, type: "workflow", style: { width: 280 }, data: { label: node.label, definition: byType.get(node.type), stage: run?.stages?.find((stage) => stage.key === node.id), inputTypes: incomingTypes(node) }, selected: selected === node.id }));
  function moveNodes(changes) {
    let measured = false;
    for (const change of changes) {
      if (change.type !== "dimensions" || !(change.dimensions?.width > 0) || !(change.dimensions?.height > 0)) continue;
      const previous = nodeMeasurements.current.get(change.id);
      if (previous && Math.abs(previous.width - change.dimensions.width) < .5 && Math.abs(previous.height - change.dimensions.height) < .5) continue;
      // Keep geometry through other renders before the next animation frame.
      nodeMeasurements.current.set(change.id, change.dimensions); measured = true;
    }
    if (measured && !measurementFrame.current) measurementFrame.current = requestAnimationFrame(() => {
      measurementFrame.current = 0;
      refreshMeasurements(value => value + 1);
    });
    if (readOnly) {
      const positions = changes.filter(change => change.type === "position" && change.position);
      if (positions.length) setRunView(view => ({ ...view, positions: { ...view.positions, ...Object.fromEntries(positions.map(change => [change.id, change.position])) } }));
    } else if (changes.some(change => change.type === "position" || change.type === "remove")) {
      const next = applyNodeChanges(changes, flowNodes);
      changeGraph({ ...graph, nodes: graph.nodes.filter(node => next.some(n => n.id === node.id)).map(node => ({ ...node, position: next.find(n => n.id === node.id)?.position || node.position })) }, false);
    }
  }
  const viewport = readOnly ? runView.viewport : draft?.viewport;
  const flowEdges = graph.edges.map((edge) => {
    const active = run?.stages?.some((stage) => stage.key === edge.target && stage.status === "running");
    // The execution graph identifies connections by endpoints. React Flow also
    // requires a unique rendering ID, including for graphs from plan templates.
    const id = JSON.stringify([edge.source, edge.sourceHandle || "output", edge.target, edge.targetHandle]);
    const type = workflowConnectionType(edge, nodesById, byType);
    return { ...edge, id, className: `wf-edge-${type}`, ariaLabel: `${edge.source} to ${edge.target} · ${workflowDataTypes[type].label}`,
      animated: active, style: { stroke: workflowTypeColor(type), strokeWidth: active ? 2.5 : 1.8, strokeDasharray: workflowDataTypes[type].pattern } };
  });
  const prepared = resources.datasets;
  const availableModels = [...resources.models, ...models.filter(model => model.kind === "directory" && model.format === "model-directory")];
  const selectedModel = availableModels.find(model => model.id === graph.nodes.find(node => node.type === "model")?.settings.model_id);
  function importTrainingSettings() {
    const source = selectedModel?.training_config;
    if (!source) return;
    const defaults = Object.fromEntries(definition.fields.map(field => [field.key, copy(field.default)]));
    const settings = Object.fromEntries(Object.entries({ ...defaults, ...source, method: current.settings.method, node_name: selectedModel.node_name }).filter(([key]) => key in defaults));
    const omitted = new Set(["gpu_ids", "dataset_artifact", "dataset_sources", "dataset_root", "validation_source", "word_vocabulary_source", "initial_reader_path", "resume_from_checkpoint", "storage_publication", "training_image", "gpu_budget_path", "gpu_budget_hours", "gpu_budget_shutdown_seconds", "max_runtime_seconds", "workflow_deadline_seconds", "workflow_reserved_hours"]);
    const advanced = Object.fromEntries(Object.entries(source).filter(([key]) => !(key in defaults) && !omitted.has(key)));
    const inputId = graph.edges.find(edge => edge.target === selected && edge.targetHandle === "dataset")?.source;
    changeGraph({ ...graph, nodes: graph.nodes.map(node => node.id === selected ? { ...node, settings: { ...settings, gpu_ids: current.settings.gpu_ids, max_minutes: current.settings.max_minutes }, advanced } : node.id === inputId && node.type === "verify" ? { ...node, advanced: { ...node.advanced, feature_cache_paths: advanced.feature_cache_paths || [] } } : node) });
  }
  function fieldControl(field) {
    const value = current.settings?.[field.key] ?? field.default; const id = fieldId(`wf-${current.id}-${field.key}`); const props = { id, className: "text-input", value, disabled: busy || (readOnly && !canRecover), onChange: (event) => settings({ [field.key]: field.type === "number" ? (event.target.value === "" ? "" : Number(event.target.value)) : event.target.value }) };
    let control;
    if (field.type === "schema") control = <React.Suspense fallback={<p role="status">Loading operation settings…</p>}><ExecutorParameters key={id} id={id} schema={{ ...withResources(field.schema, nodes, resources, { ...current.settings, ...value }, observations), title: field.label, description: field.help || field.schema.description }} value={value} disabled={busy || (readOnly && !canRecover) || completeState} Help={FieldHelp} onChange={next => settings({ [field.key]: next })}
      formContext={{ fetchJson, path, storageNode:current.settings.node_name, credentialProfiles:resources.credential_profiles, sourceType:value?.source_type || field.schema.properties?.source_type?.default }}
      uiSchema={{ ...(value?.source_type === "storage" && field.schema.properties?.source ? { source:{ "ui:widget":"TrainingStorageSource" } } : {}),
        ...(field.schema.properties?.credential_profile ? {credential_profile:{"ui:widget":"TrainingCredentialSelect"}} : {}) }} /></React.Suspense>;
    else if (field.type === "boolean") control = <input id={id} type="checkbox" checked={value === true} disabled={props.disabled} onChange={event => settings({ [field.key]: event.target.checked })} />;
    else if (["string_list", "number_list", "source_weights", "named_limits"].includes(field.type)) control = <TrainingValues key={id} id={id} value={value} type={field.type} disabled={busy || (readOnly && !canRecover)} onChange={next => settings({ [field.key]: next })} retainedText={parameterDrafts.current.get(id)} onDraftChange={text => { if (text === null) parameterDrafts.current.delete(id); else parameterDrafts.current.set(id, text); }} onValidityChange={valid => { if (valid) invalidFields.current.delete(id); else invalidFields.current.set(id, current.id); }} />;
    else if (field.type === "gpus") {
      const remote = definition.controller_check;
      const obs = remote ? remote.nodes.find(node => node.node_name === current.settings.node_name) : observations.find((o) => o.node_name === current.settings.node_name);
      const devices = obs?.gpu_telemetry?.devices || [];
      control = <fieldset className="wf-gpu-options"><legend className="sr-only">{field.label}</legend>{devices.map((gpu) => { const index = String(gpu.gpu_device); return <label key={index}><input type="checkbox" disabled={busy || (readOnly && !canRecover)} checked={Array.isArray(value) && value.includes(index)} onChange={(event) => settings({ gpu_ids: event.target.checked ? [...value, index] : value.filter((i) => i !== index) })} />GPU {index} · {gpu.name || "NVIDIA"}<small>{Number.isFinite(gpu.free_vram_mb) && !(gpu.total_vram_mb === 0 && gpu.free_vram_mb === 0) ? `${gpu.free_vram_mb} MiB free` : "Free GPU memory not reported"}</small></label>; })}{!devices.length && <p className="list-detail">Select a node with GPU telemetry.</p>}</fieldset>;
    } else if (field.type === "node") {
      const needsGpu = definition.fields.some(item => item.type === "gpus");
      const remote = definition.controller_check;
      const choices = remote ? remote.nodes.filter(node => node.session_state === "connected").map(node => ({ value: node.node_name, label: `${remote.name} · ${node.node_name}` })) : needsGpu ? cudaTrainingNodes(nodes, observations) : nodes;
      const unavailable = value && !choices.some(node => (node.value || node.node_name) === value);
      control = <><select {...props}><option value="">{needsGpu ? "Select a CUDA node" : "Select a node"}</option>{unavailable && <option value={value} disabled>{value} · {needsGpu ? "CUDA telemetry unavailable" : "unavailable"}</option>}{choices.map(node => <option key={node.value || node.node_name} value={node.value || node.node_name}>{node.label || node.node_name || node.value}</option>)}</select>{needsGpu && !choices.length && <p className="list-detail">No registered node reports CUDA GPUs. Check its connection and GPU telemetry.</p>}</>;
    }
    else if (field.type === "artifact") control = <select {...props}><option value="">Select a saved resource</option>{resources.artifacts?.map(item => <option key={item.id} value={item.id}>{item.name} · {item.kind} · {item.storage_node}</option>)}</select>;
    else if (field.type === "dataset") control = <select {...props}><option value="">Select a verified version</option>{prepared.map((dataset) => <option key={dataset.id} value={dataset.id}>{dataset.name || dataset.id} · {dataset.artifact.storage_node_name} · {dataset.artifact.version}</option>)}</select>;
    else if (field.type === "checkpoint_job") control = <select {...props} onChange={event => { const source = resources.checkpoint_jobs?.find(job => job.id === event.target.value); settings({ source_job_id: event.target.value, checkpoint_step: 0, node_name: source?.node_name || "" }); }}><option value="">Select a training action</option>{resources.checkpoint_jobs?.map(job => <option key={job.id} value={job.id}>{job.name || job.id} · {job.node_name}</option>)}</select>;
    else if (current.type === "checkpoint" && field.key === "checkpoint_step") control = <select {...props}><option value={0}>Select a saved step</option>{resources.checkpoint_jobs?.find(job => job.id === current.settings.source_job_id)?.checkpoints.map(checkpoint => <option key={checkpoint.step} value={checkpoint.step}>Step {checkpoint.step}</option>)}</select>;
    else if (field.type === "feature_cache") control = <select {...props} onChange={(event) => { const job = jobs.find((j) => j.id === event.target.value); settings({ reuse_job_id: event.target.value, ...(job ? { node_name: job.node_name, audio_feature_layer: job.training_config?.audio_feature_layer || "projected" } : {}) }); }}><option value="">Build a new cache</option>{jobs.filter((j) => j.method === "ctc_cache" && j.status === "completed").map((j) => <option key={j.id} value={j.id}>{j.output_name || j.id}</option>)}</select>;
    else if (field.type === "split") {
      const splits = workflowDatasetSplits(graph, current.id, prepared, definitions).filter(split => split !== "train");
      const options = [...new Set([...(splits.length ? splits : ["test", "validation"]), value])];
      control = <select {...props}>{options.map(split => <option key={split} value={split}>{split}</option>)}</select>;
    }
    else if (field.type === "select") control = <select {...props}>{field.options.map(([key, label]) => <option key={key} value={key}>{label}</option>)}</select>;
    else if (field.type === "model") control = <select {...props} onChange={(event) => { const m = availableModels.find((item) => (item.id || item.path) === event.target.value); settings({ model_id: event.target.value, model_path: m?.path || "", node_name: m?.node_name || "", source_job_id: m?.job_id || "" }); }}><option value="">Select a model</option>{availableModels.map((m) => <option key={m.id || m.path} value={m.id || m.path}>{m.name || m.path} · {m.node_name}</option>)}</select>;
    else control = <input {...props} readOnly={current.type === "model" && field.key === "model_path" && Boolean(current.settings.source_job_id)} type={field.type === "number" ? "number" : "text"} step={field.type === "number" ? "any" : undefined} min={field.min} max={field.max} />;
    if (field.type === "schema") return <div className="wf-field" key={field.key}>{control}</div>;
    return <div className="wf-field" key={field.key}><div className="wf-field-title"><label htmlFor={id}>{field.label}</label><WorkflowFieldType field={field} /><FieldHelp label={field.label}>{current.type === "model" && field.key === "model_path" && current.settings.source_job_id ? "The encoder directory comes from the selected completed reader. NAIM restores its trained reader output separately. Select another model to change the source." : field.help}{field.options && <ul>{field.options.map(([key, label]) => <li key={key}>{label}</li>)}</ul>}</FieldHelp></div>{control}</div>;
  }
  async function recovery(action) {
    if (action === "new_attempt") {
      if (executorDigest && !executorUpdate) throw new Error("The registered executor changed. Select its current version or the recorded executor.");
      const invalid = [...invalidFields.current.values()].some(id => id === selected);
      if (invalid) throw new Error("Correct the marked parameter fields before starting this attempt.");
    }
    const changes = recoverySettings[selected];
    await fetchJson(path(`runs/${run.id}/blocks/${selected}/recover`), send("POST", {
      action, ...(action === "new_attempt" ? {
        ...(executorUpdate ? {executor_update:executorUpdate.sha256, update_pending_executor:updatePendingExecutor && !completeState} : {}),
        use_current_runtime: usesLegacyRuntime, update_pending_runtime: usesLegacyRuntime && updatePendingRuntime,
        ...(changes && Object.keys(changes).length ? { settings: changes } : {}),
        ...(recoverySource ? { recovery_input: { mode: recoverySource.mode, version: recoverySource.version } } : {}),
        ...(recoveryBudget !== null ? { gpu_budget_hours: Number(recoveryBudget) } : {}),
      } : {}),
    }));
    const next = (await fetchJson(path(`runs/${run.id}/snapshot`))).run;
    setRun(next); setDraft({ graph: next.graph, output_name: next.output_name });
    if (action === "new_attempt") { setRecoverySettings({}); setRecoverySources({}); setRecoveryBudget(null); setUpdatePendingExecutor(false); parameterDrafts.current.clear(); invalidFields.current.clear(); }
  }
  const report = currentStage?.job?.result || currentStage?.result;
  const canRetryPublication = report?.storage_publication &&
    (report.storage_publication.status === "failed" ||
      (report.compute_status === "completed" && report.storage_publication.status === "publishing"));
  const content = <section className={`wf-workspace ${expanded ? "wf-expanded" : ""}`} aria-label="Training workflow">
    <header className="wf-header"><div><span className="section-label">Training plan</span><h3>{run ? run.output_name : runId ? "Training workflow" : "Build a training workflow"}</h3><p className="list-detail">{runId ? "Follow actions, results and recovery in this experiment." : "Connect actions. Set limits. Follow the complete experiment."}</p></div><div className="toolbar">{!runId && <button type="button" className="ghost-button" aria-expanded={showExecutors} onClick={() => setShowExecutors(value => !value)}>Manage executors</button>}<button ref={expandButton} type="button" className="ghost-button" aria-pressed={expanded} onClick={() => setExpanded(!expanded)}>{expanded ? "Exit expanded view" : "Expand editor"}</button><a className="ghost-button" href={`${publicPath("/")}?page=settings#email-heading`} onClick={(event) => { if (!readOnly) { event.preventDefault(); act(async () => { await flush(); window.location.href = `${publicPath("/")}?page=settings#email-heading`; }); } }}>Email settings</a></div></header>
    {showExecutors && <React.Suspense fallback={<p role="status">Loading executors…</p>}><TrainingExecutors fetchJson={fetchJson} path={path} canRegister={canRegister} Help={FieldHelp} onRegistered={async () => { setDefinitions((await fetchJson(path("blocks"))).blocks); setResources({ datasets:[], models:[], artifacts:[], ...await fetchJson(path("resources")) }); }} /></React.Suspense>}
    {snapshotError && <div className="error-banner" role="alert">Run status: {snapshotError}. The next read will retry.</div>}
    {error && <div className="error-banner" role="alert">{error}<button type="button" className="ghost-button" onClick={() => setError("")}>Dismiss</button></div>}
    {runId && !run && <p role="status">Loading run workflow…</p>}
    {!draft && !runId && drafts.length > 0 && <div className="wf-field"><label htmlFor={fieldId("wf-open-draft")}>Open a saved draft</label><select id={fieldId("wf-open-draft")} className="text-input" defaultValue="" onChange={event => act(async () => accept((await fetchJson(path(`drafts/${event.target.value}`))).draft))}><option value="">Choose a draft</option>{drafts.map(item => <option key={item.id} value={item.id}>{item.output_name || item.id}</option>)}</select></div>}
    {!draft && !runId && <React.Suspense fallback={<p role="status">Loading plan templates…</p>}><TrainingPlanGenerator fetchJson={fetchJson} path={path} nodes={nodes} resources={resources} observations={observations} Help={FieldHelp} onCreated={value => { accept(value); setDrafts(items => [value, ...items]); }} /></React.Suspense>}
    {!draft && !runId && <div className="wf-welcome"><span className="wf-emblem" aria-hidden="true">◇</span><h4>Build a custom workflow</h4><p>Add actions from any installed method, then connect their inputs and outputs.</p><div className="toolbar"><button className="primary-button" disabled={!definitions.length || busy} type="button" onClick={() => act(() => create("empty"))}>Create empty workflow</button><button className="ghost-button" disabled={!definitions.length || busy} type="button" onClick={() => act(() => create("speech"))}>Create speech workflow</button><button className="ghost-button" disabled={!definitions.length || busy} type="button" onClick={() => act(() => create("lora"))}>Create LoRA workflow</button></div></div>}
    {draft && <>
      <div className="wf-plan-settings">
        <div className="wf-field"><div className="wf-field-title"><label htmlFor={fieldId("wf-name")}>Run name</label><FieldHelp label="Run name">A name for the whole experiment. All stages and attempts stay in one History entry.</FieldHelp></div><input id={fieldId("wf-name")} className="text-input" disabled={readOnly} value={draft.output_name || ""} onChange={(event) => update({ output_name: event.target.value })} /></div>
        <div className="wf-field"><div className="wf-field-title"><label htmlFor={fieldId("wf-budget")}>Run budget · GPU-hours</label><FieldHelp label="Run budget">The allowance for this run across all nodes and attempts. If you select an experiment budget, both limits apply. File-only work can use zero. One hour on two allocated GPUs uses two GPU-hours. Retrying a file transfer does not repeat compute.</FieldHelp></div><input id={fieldId("wf-budget")} className="text-input" type="number" min="0" step="any" disabled={readOnly} value={draft.gpu_budget_hours ?? run?.budget?.limit_hours ?? ""} onChange={(event) => update({ gpu_budget_hours: Number(event.target.value) })} /></div>
        <div className="wf-field"><div className="wf-field-title"><label htmlFor={fieldId("wf-operator")}>Responsible user</label><FieldHelp label="Responsible user">Existing administrator or training operator who receives run notifications. All administrators can open and control this run. Leave blank to use your account.</FieldHelp></div><input id={fieldId("wf-operator")} className="text-input" disabled={readOnly} value={run?.operator?.username || draft.operator_username || ""} onChange={event => update({ operator_username: event.target.value.trim() })} placeholder="Your account" /></div>
        {(resources.storage_nodes?.length > 0 || graph.nodes.some(node => node.type.startsWith("runtime."))) && <div className="wf-field"><div className="wf-field-title"><label htmlFor={fieldId("wf-storage")}>Output storage</label><FieldHelp label="Output storage">The storage node that retains checked model packages, datasets and reports after compute ends.</FieldHelp></div><select id={fieldId("wf-storage")} className="text-input" disabled={readOnly} value={outputStorage} onChange={event => update({ storage_node: event.target.value })}><option value="">Select storage</option>{outputStorage && !resources.storage_nodes?.some(node => node.node_name === outputStorage) && <option value={outputStorage} disabled>{outputStorage}{readOnly ? "" : " · not listed"}</option>}{resources.storage_nodes?.map(node => <option key={node.node_name} value={node.node_name}>{node.node_name}{node.connected ? "" : " · disconnected"}</option>)}</select></div>}
        {!readOnly && <div className="wf-field"><label htmlFor={fieldId("wf-draft")}>Saved drafts</label><select id={fieldId("wf-draft")} className="text-input" value={draft.id} onChange={(event) => act(async () => { await flush(); accept((await fetchJson(path(`drafts/${event.target.value}`))).draft); })}>{drafts.map((d) => <option key={d.id} value={d.id}>{d.output_name || d.id}</option>)}</select></div>}
        {!readOnly && <TrainingBudgetSelector fetchJson={fetchJson} path={path} value={draft.experiment_budget_id || ""} onChange={value => update({ experiment_budget_id: value })} disabled={busy} Help={FieldHelp} owner={draft.operator_username || ""} onBusy={setBudgetBusy} />}
      </div>
      {runId && <TrainingStorage runId={runId} fetchJson={fetchJson} path={path} canManage={canManage} canConfigure={canRegister} nodeNames={[...new Set([run?.storage_node, ...(run?.graph?.nodes || []).map(node => node.settings?.node_name)].filter(Boolean))]} />}
      <TrainingBudgetSummary budget={run?.experiment_budget} fetchJson={fetchJson} path={path} canManage={canManage} Help={FieldHelp} onChanged={budget => setRun(current => ({ ...current, experiment_budget: budget }))} />
      {run && <div className="wf-run-summary" role="status"><span className="tag">{statusText(run.status)}</span><span>{run.completed_stages} / {run.total_stages} stages</span><span>Run GPU-hours: {number(run.budget?.used_hours)} used · {number(run.budget?.reserved_hours)} reserved · {number(Math.max(0, (run.budget?.limit_hours ?? 0) - (run.budget?.used_hours ?? 0)))} unspent · {number(run.budget?.remaining_hours)} available to reserve</span></div>}
      {run?.status === "completed" && <WorkflowResults run={run} />}
      {!readOnly && <div className="toolbar"><button type="button" className="ghost-button" disabled={busy || !graph.nodes.length} onClick={() => act(async () => {
        const saved = await flush();
        const response = await fetchJson(path(`drafts/${encodeURIComponent(saved.id)}/estimate`));
        if (response.revision === revision.current) setEstimate(response.estimate);
      })}>Estimate resources</button></div>}
      {!readOnly && <TrainingEstimate estimate={estimate} />}
      <div className="wf-toolbar"><div className="toolbar"><button className={`ghost-button ${mode === "graph" ? "is-current" : ""}`} type="button" aria-pressed={mode === "graph"} onClick={() => setMode("graph")}>Graph</button><button className={`ghost-button ${mode === "list" ? "is-current" : ""}`} type="button" aria-pressed={mode === "list"} onClick={() => setMode("list")}>Steps</button><button type="button" className="ghost-button" onClick={arrangeGraph}>Arrange</button>{!readOnly && <><button type="button" className="ghost-button" aria-expanded={catalog} onClick={() => setCatalog(!catalog)}>Add action</button><button type="button" className="ghost-button" disabled={!past.length} onClick={() => { setFuture((items) => [copy(graph), ...items]); const prev = past.at(-1); setPast(past.slice(0, -1)); changeGraph(prev, false); }}>Undo</button><button type="button" className="ghost-button" disabled={!future.length} onClick={() => { setPast((items) => [...items, copy(graph)]); const next = future[0]; setFuture(future.slice(1)); changeGraph(next, false); }}>Redo</button></>}</div><span role="status">{readOnly ? (canRecover ? "Edit the next attempt below · Changes apply when you start it" : "Drag blocks to arrange this view · Run settings are locked") : saveState}</span></div>
      {catalog && !readOnly && <section className="wf-catalog" aria-label="Action catalogue"><label htmlFor={fieldId("wf-search")}>Find an action</label><input id={fieldId("wf-search")} className="text-input" type="search" value={search} onChange={(event) => setSearch(event.target.value)} /><div>{definitions.filter((d) => `${d.label} ${d.description}`.toLowerCase().includes(search.toLowerCase())).map((d) => <button type="button" className="wf-catalog-action" key={d.type} onClick={() => { const id = `action-${crypto.randomUUID().slice(0, 8)}`; const added = { id, type: d.type, version: d.version, position: { x: 80, y: graph.nodes.length * 80 }, settings: Object.fromEntries(d.fields.map((f) => [f.key, copy(f.default)])) }; changeGraph({ ...graph, nodes: [...graph.nodes, added] }); setSelected(id); setCatalog(false); }}><strong>{d.label}</strong><span>{d.description}</span></button>)}</div></section>}
      {runId && <label className="wf-email-choice"><input type="checkbox" checked={followActive} onChange={event => setFollowActive(event.target.checked)} />Follow active action</label>}
      <WorkflowLegend />
      <div className={`wf-editor${graph.nodes.length ? "" : " is-empty"}`}>
        {mode === "graph" ? <div className="wf-canvas">{graph.nodes.length > 0 && (!expanded || expandedReady) && <ReactFlow id={instanceId} colorMode="dark" onInit={instance => { flowInstance.current = instance; }} nodes={flowNodes} edges={flowEdges} nodeTypes={nodeTypes} fitView={!viewport} defaultViewport={viewport} fitViewOptions={{ minZoom: .1, maxZoom: .9, padding: .15 }} onMoveEnd={(event, viewport) => { if (event) { if (readOnly) setRunView(view => ({ ...view, viewport })); else update({ viewport }); } }} onNodeDragStart={() => { if (!readOnly) { setPast((items) => [...items.slice(-39), copy(graph)]); setFuture([]); } }} minZoom={.1} maxZoom={1.5} onNodeClick={(_, node) => chooseAction(node.id)} onNodesChange={moveNodes} onConnect={connect} nodesDraggable nodesConnectable={!readOnly} deleteKeyCode={null}><Background gap={24} color="var(--grid)" /><Controls showInteractive={false} /></ReactFlow>}</div> : <ol ref={actionList} className="wf-step-list">{stepNodes.map((node, i) => { const state = run?.stages?.find((s) => s.key === node.id); const kind = workflowBlockKinds[workflowBlockKind(byType.get(node.type))]; return <li key={node.id}><button type="button" style={{ "--wf-block-color": workflowTypeColor(kind.tone) }} className={`wf-step ${selected === node.id ? "is-selected" : ""}`} aria-pressed={selected === node.id} onClick={() => chooseAction(node.id)}><span className="wf-step-index">{i + 1}</span><span><strong>{node.label || byType.get(node.type)?.label}</strong><small>{kind.label} · {byType.get(node.type)?.description}</small></span><WorkflowStatus status={state?.status} /></button></li>; })}</ol>}
        <aside ref={actionPanel} className="wf-inspector" aria-label="Selected action">
          {!current ? <p>{graph.nodes.length ? "Select an action to inspect its settings." : "Select Add action to start this workflow."}</p> : <>{mode === "list" && <button className="ghost-button wf-back-actions" type="button" onClick={backToActions}>Back to actions</button>}<div className="wf-inspector-heading"><div><span className="wf-inspector-kind" style={{ color: workflowTypeColor(workflowBlockKinds[workflowBlockKind(definition)].tone) }}>{workflowBlockKinds[workflowBlockKind(definition)].label}</span><h4 ref={actionHeading} tabIndex={-1}>{current.label || definition?.label}</h4></div>{!readOnly && <button className="ghost-button" type="button" aria-label="Remove selected action" onClick={() => { changeGraph({ nodes: graph.nodes.filter((n) => n.id !== selected), edges: graph.edges.filter((e) => e.source !== selected && e.target !== selected) }); setSelected(""); }}>×</button>}</div><p className="list-detail">{definition?.description}</p><TrainingAttemptSource ports={definition?.inputs} pending={currentStage?.recovery_pending} selection={currentStage?.recovery_pending ? currentStage.recovery_input : recorded?.recovery_input} />{currentStage?.recovery_pending && <p role="status" className="list-detail">The next attempt is queued. Waiting for its inputs or resources.</p>}
            {!readOnly && <div className="wf-field"><div className="wf-field-title"><label htmlFor={fieldId("wf-action-name")}>Action name</label><FieldHelp label="Action name">A name that makes this action easy to distinguish from other actions of the same type.</FieldHelp></div><input id={fieldId("wf-action-name")} className="text-input" value={current.label || definition?.label || ""} onChange={(event) => changeGraph({ ...graph, nodes: graph.nodes.map((node) => node.id === selected ? { ...node, label: event.target.value } : node) })} /><button className="ghost-button" type="button" onClick={() => { const id = `action-${crypto.randomUUID().slice(0, 8)}`; const duplicate = { ...copy(current), id, label: `${current.label || definition.label} copy`, position: { x: current.position.x + 40, y: current.position.y + 60 } }; changeGraph({ nodes: [...graph.nodes, duplicate], edges: [...graph.edges, ...graph.edges.filter((e) => e.target === current.id).map((e) => ({ ...e, id: `${e.source}-${id}-${e.targetHandle}`, target: id }))] }); setSelected(id); }}>Duplicate action</button></div>}
            {!!definition?.inputs.length && <fieldset className="wf-inputs"><legend>{(currentStage?.recovery_pending ? currentStage.recovery_input : recorded?.recovery_input) ? "Plan connections" : "Connections"}</legend>{definition.inputs.map((port) => <div className="wf-field" key={port.key}><div className="wf-field-title">{port.multiple ? <span>{inputLabel(port)}{port.required ? "" : " · optional"}</span> : <label htmlFor={fieldId(`wf-port-${port.key}`)}>{inputLabel(port)}{port.required ? "" : " · optional"}</label>}<WorkflowType type={incomingTypes(current)[port.key] || workflowPortType(port)} /><FieldHelp label={`${inputLabel(port)} connection`}>{port.description || `Connect a ${port.type} output. This action waits for its connected inputs to finish.`}</FieldHelp></div>{port.multiple ? <MultipleInputConnections {...{ port, graph, selected, byType, readOnly, connect, changeGraph }} /> : <select className="text-input" id={fieldId(`wf-port-${port.key}`)} disabled={readOnly} value={(() => { const edge = graph.edges.find(e => e.target === selected && e.targetHandle === port.key); return edge ? (edge.sourceHandle && edge.sourceHandle !== "output" ? `${edge.source}::${edge.sourceHandle}` : edge.source) : ""; })()} onChange={(event) => { if (event.target.value) { const [source, sourceHandle = "output"] = event.target.value.split("::"); connect({ source, sourceHandle, target: selected, targetHandle: port.key }); } else changeGraph({ ...graph, edges: graph.edges.filter((e) => e.target !== selected || e.targetHandle !== port.key) }); }}><option value="">Choose an output</option>{graph.nodes.filter(n => n.id !== selected).flatMap(n => workflowOutputs(byType.get(n.type)).filter(output => acceptsOutput(port, output.type)).map(output => <option key={`${n.id}::${output.key}`} value={output.key === "output" ? n.id : `${n.id}::${output.key}`}>{n.label || byType.get(n.type)?.label} · {output.label || output.type}</option>))}</select>}</div>)}</fieldset>}
            {current.type === "dataset" && <p className="list-detail">Verified versions from connected storage nodes. Input files are transferred and checked before GPU allocation.</p>}
            {current.type === "train" && selectedModel?.training_config && !readOnly && <section className="wf-continuation"><h5>Continue the selected reader</h5><p className="list-detail">Keep its decoder, development rules and compatible feature caches. The new run has its own GPU budget and optimizer state.</p><button className="ghost-button" type="button" onClick={importTrainingSettings}>Use previous training settings</button>{current.advanced?.feature_cache_paths && <p className="list-detail">Reusing {current.advanced.feature_cache_paths.length} feature caches. Files and dictionary checksums are verified on the worker.</p>}</section>}
            {canRecover && <p className="list-detail" role="status">These parameter changes apply to the next attempt. Earlier attempts keep their settings and results.</p>}
            {definition?.fields.filter((f) => !f.advanced && (!f.when_empty || !current.settings[f.when_empty]) && (!f.when || Object.entries(f.when).every(([key, options]) => options.includes(current.settings[key])))).map(fieldControl)}
            {definition?.fields.some((f) => f.advanced) && <details className="wf-advanced"><summary>Additional settings</summary>{definition.fields.filter((f) => f.advanced && (!f.when_empty || !current.settings[f.when_empty]) && (!f.when || Object.entries(f.when).every(([key, options]) => options.includes(current.settings[key])))).map(fieldControl)}</details>}
            {current.advanced && Object.keys(current.advanced).length > 0 && <details className="wf-advanced"><summary>Retained training settings</summary><p className="list-detail">These settings come from the selected completed experiment. Current dataset, GPU budget and time limits replace the old execution settings.</p><dl>{Object.entries(current.advanced).map(([key, value]) => <div key={key}><dt>{key.replaceAll("_", " ")}</dt><dd className="wf-path">{typeof value === "object" ? JSON.stringify(value) : String(value)}</dd></div>)}</dl></details>}
            {currentStage?.job_id && <div className="wf-reconcile"><button className="ghost-button" type="button" disabled={busy} onClick={() => act(() => recovery("reconcile"))}>Reconcile worker execution</button>{currentStage.job?.reconciliation && <p className="list-detail">Worker check: {statusText(currentStage.job.reconciliation.status)} · {currentStage.job.reconciliation.result?.state || "Waiting for confirmation"}</p>}</div>}
            {!canRecover && canRetryPublication && <section className="wf-recovery" aria-label="Recover file transfer"><h5>Recover file transfer</h5><p className="list-detail">Compute finished. Retry sending saved files without training again.</p><button className="primary-button" type="button" disabled={busy || !canManage} onClick={() => act(() => recovery("retry_transfer"))}>Retry file transfer</button></section>}
            {currentStage?.release_progress && <section className="wf-recovery" aria-label="Workspace release progress"><h5>Local working copies</h5><p role="status">{currentStage.release_progress.completed} of {currentStage.release_progress.total} workspaces released. {currentStage.release_progress.retained} attempts kept for recovery.</p><progress aria-label="Workspace release" value={currentStage.release_progress.completed} max={Math.max(1,currentStage.release_progress.total)} /></section>}
            {currentStage?.budget_wait && <p className="list-detail" role="status">{currentStage.budget_wait} Open the shared budget above to review its limit and reservations.</p>}
            {currentStage?.error_message && <p className="training-error" role="alert">{currentStage.error_message}</p>}
            {currentStage && ["failed", "stopped", "awaiting_budget"].includes(currentStage.status) && <div className="wf-recovery"><h5>Recover this action</h5>{current.type.startsWith("runtime.") && <TrainingRecoverySource id={fieldId("wf-recovery-source")} options={currentStage.recovery_options} selected={recoverySource} disabled={busy || !canManage} Help={FieldHelp} onChange={source => {
              setRecoverySources(previous => ({ ...previous, [selected]: recoverySourceKey(source) }));
              if (source?.mode === "full_state") setRecoveryExecutors(previous => ({...previous,[selected]:""}));
              if (source?.mode === "full_state") setRecoverySettings(previous => {
                const values = { ...(previous[selected] || {}) }; delete values.parameters;
                return { ...previous, [selected]: values };
              });
            }} />}{current.type.startsWith("runtime.") && <TrainingExecutorVersion id={fieldId("wf-recovery-executor")} options={completeState && recoverySource?.executor ? [recoverySource.executor] : currentStage.executor_versions}
              selected={completeState && recoverySource?.executor ? recoverySource.executor.sha256 : executorDigest} disabled={busy || !canManage || completeState}
              onChange={digest => { setUpdatePendingExecutor(false); setRecoveryExecutors(previous => ({...previous,[selected]:digest})); setRecoverySettings(previous => { const values={...(previous[selected] || {})}; delete values.parameters; return {...previous,[selected]:values}; }); parameterDrafts.current.clear(); invalidFields.current.clear(); }} Help={FieldHelp} />}{canManage && <div className="wf-field"><div className="wf-field-title"><label htmlFor={fieldId("wf-recovery-budget")}>Run budget for the next attempt · GPU-hours</label><FieldHelp label="Recovery run budget">The total run allowance includes every earlier attempt and all remaining actions. Increase it only when you want to allow more GPU time. The new limit applies when you start the next attempt.</FieldHelp></div><input id={fieldId("wf-recovery-budget")} className="text-input" type="number" step="any" min={run.budget?.limit_hours} disabled={busy || !canManage} value={recoveryBudget ?? run.budget?.limit_hours ?? ""} onChange={event => setRecoveryBudget(event.target.value)} /></div>}{canRetryPublication && <button className="primary-button" type="button" disabled={busy || !canManage} onClick={() => act(() => recovery("retry_transfer"))}>Retry file transfer</button>}{executorUpdate && !completeState && <div className="wf-field-title"><label className="wf-email-choice"><input type="checkbox" checked={updatePendingExecutor} disabled={busy || !canManage} onChange={event => setUpdatePendingExecutor(event.target.checked)} />Update connected pending actions</label><FieldHelp label="Connected executor updates">Use this executor version for connected downstream actions that have not started and still use the same recorded executor. NAIM checks their ports, CUDA requirements and parameter values before it saves any changes. Earlier attempts, other branches and separately selected versions keep their recorded executors.</FieldHelp></div>}{usesLegacyRuntime && <><div className="wf-field-title"><label className="wf-email-choice"><input type="checkbox" checked={updatePendingRuntime} disabled={busy || !canManage} onChange={event => setUpdatePendingRuntime(event.target.checked)} />Use this runtime for remaining actions</label><FieldHelp label="Runtime for remaining actions">Apply the configured runtime to actions that have not started. Each earlier attempt keeps its recorded version and results.</FieldHelp></div></>}<button className="ghost-button" type="button" disabled={busy || !canManage || Boolean(executorDigest && !executorUpdate)} onClick={() => act(() => recovery("new_attempt"))}>{completeState ? "Continue training" : recoverySource?.mode === "weights_only" ? "Start from model weights" : "Start a new attempt"}</button><p className="list-detail">This attempt uses the run's remaining GPU allowance.</p></div>}
            {currentStage?.controller_check && <section className="wf-result"><h5>Target check</h5><dl><dt>State</dt><dd>{currentStage.controller_check.state.replaceAll("_", " ")}</dd><dt>Node</dt><dd>{currentStage.controller_check.node_name}</dd>{currentStage.controller_check.assignment_id && <><dt>Worker assignment</dt><dd>{currentStage.controller_check.assignment_id}</dd></>}</dl><p className="list-detail">Input copying uses no GPU allocation. The target's measured GPU use belongs to this run's shared budget.</p></section>}
            {report && <section className="wf-result">{report.format === "naim-model-report-v1" ? <TrainingModelReport report={report} /> : <h5>Action result</h5>}{report.requires_calibration && <p>Development calibration is required before publication.</p>}{report.goal && <p>{report.goal.passed ? "Goal met" : "Goal not met"}: {report.goal.actual} / {report.goal.target}</p>}{report.storage_publication && <p>Storage: {report.storage_publication.node_name} · {report.storage_publication.status}</p>}{report.model_path && <p className="wf-path">Model: {report.model_path}</p>}{Number.isFinite(report.evaluation?.hard_wer) && <p>Mean development WER: <strong>{(report.evaluation.hard_wer * 100).toFixed(2)}%</strong></p>}{report.calibration && <p>Blank bias: {report.calibration.bias} · {report.calibration.eligible ? "Quality limits met" : "Quality limits not met"}</p>}{report.selection && <p>Selected reader gain over reference: {(100 * report.selection.relative_improvement).toFixed(2)}%</p>}{report.comparison && <dl><dt>Candidate</dt><dd>{report.comparison.candidate}</dd><dt>Baseline</dt><dd>{report.comparison.baseline}</dd></dl>}<details><summary>Technical details</summary><pre>{JSON.stringify(report, null, 2)}</pre></details></section>}
          </>}
        </aside>
      </div>
      {currentStage?.job_id && !currentStage.recovery_pending && <WorkflowActivity key={currentStage.job_id} jobId={currentStage.job_id} fetchJson={fetchJson} path={path} />}
      {validation && <section className="wf-validation" role={validation.ok ? "status" : "alert"}><strong>{validation.ok ? "Plan checks passed" : "Resolve these checks"}</strong>{validation.errors?.map((e, i) => <p key={i}>{e.block_id ? `${e.block_id}: ` : ""}{e.message}</p>)}</section>}
      {readOnly && (run.status === "stopped" || run.can_continue) && <p className="list-detail" id={fieldId("wf-continue-help")}>{run.can_continue ? "Continue with actions that have not started. Completed results stay saved." : run.completed_stages === run.total_stages ? "All actions are complete." : "Select an interrupted action to choose recovery."}</p>}
      <footer className="wf-footer">{!readOnly ? <><button type="button" className="ghost-button" disabled={busy} onClick={() => act(() => flush())}>Save draft</button><button type="button" className="ghost-button" disabled={busy || !graph.nodes.length} onClick={() => act(() => check())}>Check plan</button><button type="button" className="primary-button" disabled={busy || budgetBusy || !graph.nodes.length} onClick={() => act(() => check(true))}>{busy ? "Working…" : "Start workflow"}</button><button type="button" className="ghost-button" disabled={busy} onClick={() => act(() => create("empty"))}>New draft</button></> : <><button type="button" className="ghost-button" disabled={!canManage || busy || !["queued", "running", "stopping"].includes(run.status)} onClick={() => act(() => fetchJson(path(`runs/${run.id}/stop`), send("POST", {})))}>Stop and save</button>{run.can_continue && <button type="button" className="ghost-button" disabled={!canManage || busy} aria-describedby={fieldId("wf-continue-help")} onClick={() => act(async () => { const next = (await fetchJson(path(`runs/${run.id}/resume`), send("POST", {}))).run; setRun(next); setDraft({ graph: next.graph, output_name: next.output_name }); })}>Continue workflow</button>}<button type="button" className="ghost-button" onClick={() => { const blob = new Blob([JSON.stringify(run, null, 2)], { type: "application/json" }); const url = URL.createObjectURL(blob); const anchor = document.createElement("a"); anchor.href = url; anchor.download = `${run.id}-report.json`; anchor.click(); URL.revokeObjectURL(url); }}>Export report</button><label className="wf-email-choice"><input type="checkbox" disabled={!canManage || busy} checked={run.notifications?.enabled ?? true} onChange={(event) => act(async () => { const enabled = event.target.checked; await fetchJson(path(`runs/${run.id}/notifications`), send("PUT", { ...run.notifications, enabled })); setRun({ ...run, notifications: { ...run.notifications, enabled } }); })} />Email run events, including hourly progress</label></>}</footer>
    </>}
  </section>;
  return expanded ? createPortal(<dialog ref={dialog} className="wf-dialog" aria-label="Expanded training editor" onCancel={() => setExpanded(false)}>{content}</dialog>, document.body) : content;
}
