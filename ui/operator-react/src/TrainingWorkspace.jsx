import React, { useEffect, useRef, useState } from "react";
import { CartesianGrid, Line, LineChart, ResponsiveContainer, Tooltip, XAxis, YAxis } from "recharts";
const TrainingWorkflow = React.lazy(() => import("./TrainingWorkflow.jsx"));
import englishRecipe from "../../../runtime/training/recipes/embeddinggemma2-en-hub.json";

const runTimeFormat = new Intl.DateTimeFormat(undefined, { hour: "2-digit", minute: "2-digit", second: "2-digit", hourCycle: "h23" });
const activeStates = new Set(["queued", "running", "stopping"]);
const runStates = ["queued", "running", "stopping", "stopped", "completed", "failed"];
const stages = ["Goal", "Model", "Dataset", "Resources", "Review"];
const initialConfig = { learning_rate: 0.0002, per_device_train_batch_size: 1,
  gradient_accumulation_steps: 8, num_train_epochs: 1, save_steps: 100, save_total_limit: 2,
  logging_steps: 1, seed: 42, max_runtime_seconds: 3600, lora_r: 16, lora_alpha: 32, max_seq_length: 2048 };

export function trainingGpuDevices(node, observations) {
  const observation = observations.find((item) => item.node_name === node);
  return (observation?.gpu_telemetry?.devices || []).map((gpu) => ({ ...gpu,
    index: gpu.gpu_device, utilization_percent: gpu.gpu_utilization_pct }));
}

export function Chart({ data, title, metric }) {
  const points = data.filter((item) => Number.isFinite(item[metric]));
  if (!points.length) return <div className="training-chart-empty">{title}: waiting for measurements</div>;
  return <section className="training-chart" aria-label={title}>
    <h4>{title}</h4>
    <ResponsiveContainer width="100%" height={180} debounce={16}>
      <LineChart data={points} margin={{ top: 8, right: 16, bottom: 0, left: 0 }}>
        <CartesianGrid stroke="var(--grid)" /><XAxis dataKey="step" stroke="var(--text-dim)" />
        <YAxis width={54} stroke="var(--text-dim)" /><Tooltip contentStyle={{ backgroundColor: "var(--bg-1)", borderColor: "var(--panel-border)", color: "var(--text)" }} labelStyle={{ color: "var(--text)" }} />
        <Line dataKey={metric} stroke="var(--blue)" dot={false} isAnimationActive={false} />
      </LineChart>
    </ResponsiveContainer>
    <span className="list-detail">Latest: {points.at(-1)[metric]} at step {points.at(-1).step}</span>
  </section>;
}

export function RunProgress({ job, metrics, stage = false }) {
  const label = stage ? "Stage progress" : "Run progress";
  const latest = metrics.at(-1);
  const result = activeStates.has(job.status) ? null : job.result;
  const elapsed = result?.elapsed_seconds ?? latest?.elapsed_seconds;
  const step = result?.step ?? latest?.step;
  const limit = job.training_config?.max_runtime_seconds;
  const timePercent = Number.isFinite(elapsed) && limit > 0 ? 100 * elapsed / limit : 0;
  const stepPercent = Number.isFinite(latest?.progress_percent) ? latest.progress_percent : 0;
  const recordingPercent = Number.isFinite(latest?.cached_recordings) && latest?.total_recordings > 0 ?
    100 * latest.cached_recordings / latest.total_recordings : null;
  const completed = job.status === "completed";
  const archive = activeStates.has(job.status) && job.assignment_progress?.phase === "verifying-input-archive" ? job.assignment_progress : null;
  const archivePercent = archive?.bytes_total > 0 ? 100 * archive.bytes_done / archive.bytes_total : null;
  const hasProgress = completed || archivePercent !== null || recordingPercent !== null || Number.isFinite(latest?.progress_percent) || (Number.isFinite(elapsed) && limit > 0);
  const percent = Math.min(100, Math.max(0, completed ? 100 : archivePercent ?? recordingPercent ?? Math.max(timePercent, stepPercent)));
  const basis = completed ? (stage ? "Stage completed" : "Run completed") : archivePercent !== null ? "of input archive checked" : recordingPercent !== null ? "of reported recordings" : timePercent >= stepPercent && limit > 0 ? "of the time limit" : "of planned steps";
  const duration = (seconds) => {
    if (!Number.isFinite(seconds)) return "—";
    const value = Math.max(0, Math.floor(seconds));
    return [Math.floor(value / 3600), Math.floor(value / 60) % 60, value % 60]
      .map((part) => String(part).padStart(2, "0")).join(":");
  };
  return <section className="training-dataset-summary training-run-progress" aria-label={label}>
    <div className="card-row"><h4>{label}</h4><span className="list-detail">{!hasProgress ? "Work total not reported" : completed ? basis : `${percent.toFixed(1)}% ${basis}`}</span></div>
    {hasProgress ? <progress className="model-job-progress-bar" max="100" value={percent}
      aria-label={stage ? "Training stage progress" : "Training run progress"} aria-valuetext={completed ? basis : `${percent.toFixed(1)}% ${basis}`} />
      : <progress className="model-job-progress-bar" aria-label={stage ? "Training stage activity" : "Training run activity"} />}
    <dl className="training-run-stats">
      <div><dt>Elapsed</dt><dd>{duration(elapsed)}</dd></div>
      <div><dt>Time limit</dt><dd>{limit > 0 ? duration(limit) : "None"}</dd></div>
      <div><dt>Step</dt><dd>{Number.isFinite(step) ? step.toLocaleString() : "—"}</dd></div>
    </dl>
  </section>;
}

export function RunActivity({ job, metrics, events, logs }) {
  const latest = activeStates.has(job.status) ? events.at(-1) : null;
  const preparation = activeStates.has(job.status) && job.assignment_progress?.phase === "verifying-input-archive" ? job.assignment_progress : null;
  const measured = Object.assign({}, ...metrics);
  const timeline = [...logs.map((item) => ({ ...item, stream: "log" })),
    ...events.map((item) => ({ ...item, stream: "event" })),
    ...metrics.map((item) => ({ ...item, stream: "metric" }))]
    .sort((a, b) => (a.sequence || 0) - (b.sequence || 0)).slice(-2000);
  return <section className="training-live-activity" aria-label="Run activity">
    <h4>Current activity</h4>
    <p className="list-detail">{preparation ? `${preparation.title} · ${preparation.detail}` : <>{latest?.phase || job.phase}{latest?.file ? ` · ${latest.file}` : ""}</>}</p>
    <dl className="training-run-stats">
      {preparation && Number.isFinite(preparation.bytes_done) && <div><dt>Archive verification</dt><dd>{(preparation.bytes_done / 1024 ** 3).toFixed(2)} / {(preparation.bytes_total / 1024 ** 3).toFixed(2)} GiB</dd></div>}
      {[["Prepared recordings", "prepared_recordings"], ["Cached recordings", "cached_recordings"],
        ["Cached audio hours", "cached_audio_hours"], ["Processed rows", "processed_rows"]]
        .filter(([, key]) => Number.isFinite(measured[key])).map(([label, key]) =>
          <div key={key}><dt>{label}</dt><dd>{measured[key].toLocaleString()}</dd></div>)}
      {(latest?.phase || job.phase || "").startsWith("verifying") && Number.isFinite(measured.verification_file_bytes) && <div><dt>File verification</dt><dd>{(measured.verification_file_bytes / 1024 ** 2).toFixed(1)} / {(measured.verification_file_total_bytes / 1024 ** 2).toFixed(1)} MiB<span className="list-detail"> · {measured.verification_file}</span></dd></div>}
      {latest?.phase === "downloading" && Number.isFinite(measured.download_bytes) && <div><dt>File download</dt><dd>{(measured.download_bytes / 1024 ** 2).toFixed(1)}
        {measured.download_total_bytes > 0 ? ` / ${(measured.download_total_bytes / 1024 ** 2).toFixed(1)}` : ""} MiB</dd></div>}
      {Number.isFinite(measured.source_file_index) && <div><dt>Source file</dt><dd>{measured.source_file_index} / {measured.source_file_count}</dd></div>}
      <div><dt>Last progress update</dt><dd>{timeline.at(-1)?.ts ? runTimeFormat.format(new Date(timeline.at(-1).ts * 1000)) : "Waiting"}</dd></div>
    </dl>
    <details open><summary>Logs ({timeline.length})</summary><pre className="training-live-log" tabIndex={0} aria-label="Run log">{timeline.map((item) => {
      const { job_id, attempt, ts, sequence, source_offset, event_kind, kind, stream, ...values } = item;
      const time = ts ? runTimeFormat.format(new Date(ts * 1000)) : "";
      return `${time} [${stream}] ${JSON.stringify(values)}`;
    }).join("\n") || "Waiting for progress from the node."}</pre></details>
  </section>;
}

export function MixtureSummary({ job, metrics = [], events = [], onSourceChange }) {
  const overrides = job.training_config?.source_sampling_weights || {};
  const sources = (job.training_config?.dataset_sources || job.result?.dataset_sources || []).map(source => ({ ...source, sampling_weight: overrides[source.name] ?? source.sampling_weight }));
  if (!sources.length) return null;
  const total = sources.reduce((sum, source) => sum + Number(source.sampling_weight || 0), 0);
  const measured = Object.assign({}, ...metrics);
  const result = activeStates.has(job.status) ? null : job.result;
  const selection = result?.model_selection;
  const selected = selection?.selected_step ?? events.findLast((event) => event.phase === "checkpoint-selection")?.selected_step;
  const used = result?.gpu_budget_used_hours ?? measured.gpu_budget_used_hours;
  const limit = job.training_config?.gpu_budget_hours;
  return <section className="training-dataset-summary training-mixture" aria-label="Dataset mixture">
    <div className="card-row"><h4>Dataset mixture</h4><span className="tag">By example</span></div>
    <div className="training-table-wrap"><table><caption>Sources and development word errors</caption>
      <thead><tr><th scope="col">Source version</th><th scope="col">Share</th><th scope="col">Dev WER</th></tr></thead>
      <tbody>{sources.map((source) => <tr key={source.name}><th scope="row"><strong>{source.name}</strong>
        <span className="list-detail">{source.dataset_artifact?.version}</span></th>
        <td>{total > 0 ? `${(100 * source.sampling_weight / total).toFixed(1)}%` : "—"}</td>
        <td>{Number.isFinite(measured[`eval_${source.name}_wer`]) ? `${(100 * measured[`eval_${source.name}_wer`]).toFixed(2)}%` : "Pending"}</td></tr>)}</tbody>
    </table></div>
    {onSourceChange && sources.map((source, index) => <div className="training-field-grid" key={source.name}>
      <label className="training-field"><span>{source.name} working cache</span><input className="text-input" value={source.cache_root || ""}
        onChange={(event) => onSourceChange(index, { cache_root: event.target.value, dataset_root: `${event.target.value}/prepared` })} /></label>
      <label className="training-field"><span>{source.name} feature cache</span><input className="text-input" value={job.training_config?.feature_cache_paths?.[index] || ""}
        onChange={(event) => onSourceChange(index, null, event.target.value)} /></label>
    </div>)}
    {!onSourceChange && <dl className="training-run-stats"><div><dt>Selected checkpoint</dt><dd>{selected === 0 ? "Original reader" : Number.isFinite(selected) ? `Step ${selected.toLocaleString()}` : "Pending"}</dd></div>
      <div><dt>GPU budget used</dt><dd>{Number.isFinite(used) ? used.toFixed(3) : "—"}{limit > 0 ? ` / ${limit} h` : " h"}</dd></div></dl>}
    {selection?.last_feasible === false && <p className="list-detail">The latest checkpoint exceeds a quality limit. The selected checkpoint is kept.</p>}
  </section>;
}

export default function TrainingWorkspace({ canManage = true, canRegister = false, jobs, presets, nodes, models, observations, fetchJson, path, refreshJobs }) {
  const [stage, setStage] = useState(0);
  const [view, setView] = useState("history");
  const [busy, setBusy] = useState(false);
  const [controlBusy, setControlBusy] = useState(false);
  const [error, setError] = useState("");
  const [setup, setSetup] = useState({ method: "sft_lora", runner_profile: "hf-trl-sft",
    dataset_format: "json", base_model_path: "", dataset_source: "", node_name: "", output_root: "",
    output_name: "", model_id: "", training_config: initialConfig });
  const [advanced, setAdvanced] = useState(JSON.stringify(initialConfig, null, 2));
  const [preflight, setPreflight] = useState(null);
  const [inspection, setInspection] = useState(null);
  const [selected, setSelected] = useState(() => new URLSearchParams(window.location.search).get("run") || "");
  const [selectedKind, setSelectedKind] = useState(() => new URLSearchParams(window.location.search).has("run") ? "run" : "job");
  const [runs, setRuns] = useState([]);
  const [runDetails, setRunDetails] = useState(null);
  const [selectedStage, setSelectedStage] = useState(null);
  const [selectedAttempt, setSelectedAttempt] = useState("");
  const [setupRun, setSetupRun] = useState("");
  const [runSearch, setRunSearch] = useState("");
  const [statusFilter, setStatusFilter] = useState(null);
  const availableStatuses = [...new Set([...runStates, ...runs.map((job) => job.status)])];
  const allStatuses = statusFilter === null || availableStatuses.every((status) => statusFilter.includes(status));
  const visibleJobs = runs.filter((job) => (statusFilter === null || statusFilter.includes(job.status)) &&
    `${job.output_name || ""} ${job.id}`.toLocaleLowerCase().includes(runSearch.trim().toLocaleLowerCase()));
  function openRun(id, kind = "job") {
    setSelected(id); setSelectedKind(kind); setRunDetails(null); setSelectedStage(null); setSelectedAttempt(""); setView("history");
  }
  async function refreshHistory() {
    const response = await fetchJson(path("runs"));
    setRuns(response.runs || []);
  }
  async function refreshAll() { await Promise.all([refreshJobs(), refreshHistory()]); }
  async function attachSetupStage(key, label, jobId, prepare = false) {
    let id = setupRun;
    if (!id) {
      const response = await fetchJson(path("runs"), { method: "POST", headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ output_name: setup.output_name || "Model training", stages: prepare ?
          [{ key, label, job_ids: [jobId] }, { key: "training", label: "Training", job_ids: [] }] :
          [{ key, label, job_ids: [jobId] }] }) });
      id = response.run.id; setSetupRun(id);
    } else {
      const { run } = await fetchJson(path(`runs/${encodeURIComponent(id)}`));
      if (setup.output_name && setup.output_name !== run.output_name) await fetchJson(path(`runs/${encodeURIComponent(id)}`), {
        method: "PATCH", headers: { "Content-Type": "application/json" }, body: JSON.stringify({ output_name: setup.output_name }) });
      const stage = run.stages.find((item) => item.key === key);
      if (stage?.job_ids.length) jobId = stage.job_ids.at(-1);
      else await fetchJson(path(`runs/${encodeURIComponent(id)}/stages/${key}`), { method: "PATCH", headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ job_id: jobId }) });
    }
    return { runId: id, jobId };
  }
  async function submitPlannedJob(payload) {
    try { await fetchJson(path(`jobs/${encodeURIComponent(payload.id)}`)); return; }
    catch (failure) { if (failure.status !== 404) throw failure; }
    await fetchJson(path(), { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(payload) });
  }
  const [details, setDetails] = useState(null);
  const [metrics, setMetrics] = useState([]);
  const [logs, setLogs] = useState([]);
  const [events, setEvents] = useState([]);
  const cursors = useRef({ metrics: 0, logs: 0, events: 0 });
  const [compare, setCompare] = useState([]);
  const [comparisons, setComparisons] = useState([]);
  const [datasetMode, setDatasetMode] = useState("local");
  const [storageNode, setStorageNode] = useState("");
  const [preparationRoot, setPreparationRoot] = useState("");
  const [datasetVersion, setDatasetVersion] = useState(null);
  const [mixtureSources, setMixtureSources] = useState([]);
  const [mixtureVersion, setMixtureVersion] = useState("");
  const [mixtureRoot, setMixtureRoot] = useState("");
  const punctuation = setup.runner_profile === "hf-audio-punct";
  const speech = setup.runner_profile === "hf-audio-ctc" || punctuation;
  const devices = trainingGpuDevices(setup.node_name, observations);
  const preparedJobs = jobs.filter((job) => job.method === "dataset_prepare" && job.status === "completed");
  function storageRoot(nodeName) {
    const node = nodes.find((item) => (item.value || item.node_name) === nodeName);
    return node?.storage_root || node?.capabilities?.storage_root || node?.capacity_summary?.storage_root || "";
  }
  async function prepareDataset() {
    if (!storageNode || !preparationRoot.startsWith("/")) throw new Error("Select a storage node and an absolute dataset directory.");
    const { runId, jobId } = await attachSetupStage("dataset", "Prepare dataset", `prepare-${crypto.randomUUID()}`, true);
    await submitPlannedJob({ id: jobId, method: "dataset_prepare", runner_profile: "speech-data", dataset_format: "speech_jsonl",
        node_name: storageNode, base_model_path: preparationRoot, dataset_source: preparationRoot,
        output_root: preparationRoot, output_name: `English speech dataset · ${storageNode}`,
        training_config: { dataset_recipe: englishRecipe, gpu_ids: [], max_runtime_seconds: 21600,
          min_free_disk_bytes: 200 * 1024 ** 3, download_workers: 3 } });
    openRun(runId, "run"); await refreshAll();
  }
  async function addMixtureSource(id) {
    if (!id) return;
    const response = await fetchJson(path(`jobs/${encodeURIComponent(id)}`));
    const result = response.job?.result;
    if (!result?.inspection?.valid || !result.dataset_artifact) throw new Error("Select a verified source version.");
    if (result.dataset_sources?.length) throw new Error("Select individual sources for a mixture.");
    if (mixtureSources.some((source) => source.dataset_artifact.version === result.dataset_artifact.version &&
      source.dataset_artifact.storage_node_name === result.dataset_artifact.storage_node_name)) throw new Error("This source version is already selected.");
    const hasDictionary = Number.isFinite(result.inspection.word_count) && result.inspection.word_count > 0;
    setMixtureSources((current) => [...current, { name: result.dataset_artifact.version,
      dataset_root: result.dataset_path, dataset_artifact: result.dataset_artifact, sampling_weight: 1,
      has_dictionary: hasDictionary, vocabulary: hasDictionary && !current.some((source) => source.vocabulary), splits: Object.keys(result.inspection.splits || {}) }]);
  }
  async function prepareMixture() {
    if (!storageNode || !mixtureVersion.trim() || !mixtureRoot.startsWith("/") || mixtureSources.length < 2)
      throw new Error("Select storage, a version, an absolute output directory and at least two source versions.");
    if (mixtureSources.some((source) => !source.name.trim() || !Number.isFinite(source.sampling_weight) || source.sampling_weight <= 0) ||
      new Set(mixtureSources.map((source) => source.name)).size !== mixtureSources.length)
      throw new Error("Use distinct source names and positive weights.");
    if (!mixtureSources.some((source) => source.vocabulary)) throw new Error("Add a source with a verified dictionary.");
    if (mixtureSources.some((source) => source.dataset_artifact.storage_node_name !== storageNode))
      throw new Error("All source versions must be on the selected storage node.");
    const { runId, jobId } = await attachSetupStage("dataset", "Build dataset mixture", `mixture-${crypto.randomUUID()}`, true);
    await submitPlannedJob({ id: jobId, method: "dataset_prepare", runner_profile: "speech-data", dataset_format: "speech_jsonl", node_name: storageNode,
      base_model_path: mixtureRoot, dataset_source: mixtureRoot, output_root: mixtureRoot, output_name: mixtureVersion,
      training_config: { gpu_ids: [], dataset_recipe: { type: "mixture", version: mixtureVersion, sources: mixtureSources.map(({ has_dictionary, ...source }) => source) } } });
    openRun(runId, "run"); await refreshAll();
  }
  async function chooseDataset(id) {
    if (!id) { setDatasetVersion(null); return; }
    const response = await fetchJson(path(`jobs/${encodeURIComponent(id)}`));
    const result = response.job?.result;
    if (!result?.dataset_artifact || !result.inspection?.valid) throw new Error("This dataset has no verified version. Finish its preparation first.");
    setDatasetVersion({ ...result, jobId: id });
    const base = storageRoot(setup.node_name);
    const cache = (setup.training_config.dataset_artifact?.version === result.dataset_artifact.version ? setup.training_config.dataset_root : "") || (base ? `${base}/training/dataset-cache/${result.dataset_artifact.version}` : "");
    const sources = (result.dataset_sources || []).map((source) => {
      const cacheRoot = base ? `${base}/training/dataset-cache/${source.dataset_artifact.version}` : "";
      return { ...source, cache_root: cacheRoot, dataset_root: `${cacheRoot}/prepared` };
    });
    configure({ dataset_artifact: result.dataset_artifact, dataset_root: cache, dataset_sources: sources,
      feature_cache_paths: undefined,
      validation_source: "validation.jsonl", word_vocabulary_source: Number.isFinite(result.inspection.word_count) ? "words.json" : undefined,
      punctuation_source: "punctuation.jsonl", storage_publication: {
        node_name: result.dataset_artifact.storage_node_name, relative_root: "training/outputs" } });
    const manifest = punctuation ? "punctuation" : setup.method === "ctc_evaluate" ? "test" : "train";
    setSetup((current) => ({ ...current, dataset_source: `${cache || "/dataset-cache"}/prepared/${manifest}.jsonl` }));
  }

  function update(values) { setSetup((current) => ({ ...current, ...values })); setPreflight(null); setInspection(null); }
  function configure(values) {
    const next = { ...setup.training_config, ...values };
    update({ training_config: next }); setAdvanced(JSON.stringify(next, null, 2));
  }
  async function act(callback) {
    setBusy(true); setError("");
    try { return await callback(); } catch (failure) { setError(failure.message || String(failure)); }
    finally { setBusy(false); }
  }
  async function actControl(callback) {
    setControlBusy(true); setError("");
    try { await callback(); } catch (failure) { setError(failure.message || String(failure)); }
    finally { setControlBusy(false); }
  }
  function effectiveSetup() {
    const config = JSON.parse(advanced);
    if (!config || Array.isArray(config) || typeof config !== "object") throw new Error("Settings must be a JSON object.");
    return { ...setup, training_config: config };
  }
  async function check() {
    const effective = effectiveSetup();
    const cachePaths = effective.training_config.feature_cache_paths;
    if (Array.isArray(cachePaths) && cachePaths.some((value) => typeof value !== "string" || !value.trim()))
      throw new Error("Set a feature cache for each source, or clear all source feature cache fields.");
    const response = await fetchJson(path("preflight"), { method: "POST",
      headers: { "Content-Type": "application/json" }, body: JSON.stringify(effective) });
    setPreflight(response.preflight); return response.preflight;
  }
  async function queue(dryRun = false) {
    const effective = effectiveSetup();
    if (!setup.node_name || !setup.output_root) throw new Error("Select a training node and its output directory.");
    if (!dryRun && !effective.training_config.gpu_ids?.length) throw new Error("Select at least one GPU.");
    if (datasetMode === "storage" && (!datasetVersion || !setup.training_config.dataset_root?.startsWith("/")))
      throw new Error("Select a verified dataset version and its working cache directory.");
    const checked = await check();
    if (!checked?.ok) throw new Error("Resolve the setup errors before starting training.");
    const { runId, jobId } = await attachSetupStage("training", dryRun ? "Validate training setup" : "Training", `train-${crypto.randomUUID()}`);
    await submitPlannedJob({ ...effective, id: jobId, training_config: { ...effective.training_config, dry_run: dryRun } });
    openRun(runId, "run"); setSetupRun(""); await refreshAll();
  }
  async function control(job, action) {
    await fetchJson(path(`${job.kind === "run" ? "runs" : "jobs"}/${encodeURIComponent(job.id)}${action === "delete" ? "" : `/${action}`}`),
      { method: action === "delete" ? "DELETE" : "POST", headers: { "Content-Type": "application/json" }, body: action === "delete" ? undefined : "{}" });
    if (action === "delete") setSelected("");
    await refreshAll();
  }

  useEffect(() => {
    let live = true;
    let polling = false;
    async function poll() {
      if (polling) return;
      polling = true;
      try {
        const [history, detail] = await Promise.all([fetchJson(path("runs")),
          selected && selectedKind === "run" ? fetchJson(path(`runs/${encodeURIComponent(selected)}`)) : Promise.resolve(null)]);
        if (!live) return;
        setRuns(history.runs || []);
        setRunDetails(detail?.run || null);
      } catch (failure) { if (live) setError(failure.message); }
      finally { polling = false; }
    }
    poll(); const timer = setInterval(poll, 5000);
    return () => { live = false; clearInterval(timer); };
  }, [selected, selectedKind, fetchJson, path]);

  const stageKey = selectedStage ?? runDetails?.stages.find((item) => ["running", "stopping"].includes(item.status))?.key
    ?? runDetails?.stages.find((item) => item.status === "awaiting_review")?.key
    ?? runDetails?.stages.find((item) => !["completed", "skipped"].includes(item.status))?.key
    ?? runDetails?.stages.at(-1)?.key;
  const currentStage = runDetails?.stages.find((item) => item.key === stageKey);
  const selectedJob = runDetails?.graph ? "" : selectedKind === "run" ? (currentStage?.job_ids.includes(selectedAttempt) ? selectedAttempt : currentStage?.job?.id) || "" : selected;

  useEffect(() => {
    if (!selectedJob) { setDetails(null); return; }
    let live = true;
    let polling = false;
    cursors.current = { metrics: 0, logs: 0, events: 0 };
    setMetrics([]); setLogs([]); setEvents([]); setDetails(null);
    async function poll() {
      if (polling) return;
      polling = true;
      try {
        const root = `jobs/${encodeURIComponent(selectedJob)}`;
        const [job, measured, recorded, activity] = await Promise.all([
          fetchJson(path(root)), fetchJson(path(`${root}/metrics?limit=200&${cursors.current.metrics ? `after=${cursors.current.metrics}` : "mode=sample"}`)),
          fetchJson(path(`${root}/logs?limit=200&${cursors.current.logs ? `after=${cursors.current.logs}` : "mode=tail"}`)), fetchJson(path(`${root}/events?limit=200&${cursors.current.events ? `after=${cursors.current.events}` : "mode=tail"}`))]);
        if (!live) return;
        setDetails(job.job);
        for (const [stream, response, setter] of [["metrics", measured, setMetrics], ["logs", recorded, setLogs], ["events", activity, setEvents]]) {
          const items = response.events || [];
          if (items.length) cursors.current[stream] = items.at(-1).sequence;
          setter((current) => [...current, ...items.map((item) => ({ ...item.payload, sequence: item.sequence }))].slice(-2000));
        }
      } catch (failure) { if (live) setError(failure.message); }
      finally { polling = false; }
    }
    poll(); const timer = setInterval(poll, 5000);
    return () => { live = false; clearInterval(timer); };
  }, [selectedJob, fetchJson, path]);

  useEffect(() => {
    let live = true;
    Promise.all(compare.map((id) => fetchJson(path(runs.find((r) => r.id === id)?.kind === "run" ? `runs/${encodeURIComponent(id)}/results` : `jobs/${encodeURIComponent(id)}`))))
      .then((results) => { if (live) setComparisons(results.map((item) => item.run || item.job)); })
      .catch((failure) => { if (live) setError(failure.message); });
    return () => { live = false; };
  }, [compare, jobs, fetchJson, path]);

  const nodeControl = () => <label className="training-field"><span>Training node</span>
    <select className="text-input" value={setup.node_name} onChange={(event) => {
      update({ node_name: event.target.value, training_config: { ...setup.training_config, gpu_ids: [] } });
      setAdvanced(JSON.stringify({ ...setup.training_config, gpu_ids: [] }, null, 2));
    }}><option value="">Select a node</option>{nodes.map((node) => <option key={node.value || node.node_name} value={node.value || node.node_name}>{node.label || node.node_name}</option>)}</select>
  </label>;
  async function inspectOnNode() {
    const request = datasetMode === "storage" && datasetVersion ? { ...setup,
      node_name: datasetVersion.dataset_artifact.storage_node_name,
      dataset_source: `${datasetVersion.dataset_path}/${punctuation ? "punctuation" : setup.method === "ctc_evaluate" ? "test" : "train"}.jsonl`,
      training_config: { dataset_root: datasetVersion.dataset_path,
        dataset_sources: (datasetVersion.dataset_sources || []).map((source) => ({ ...source, dataset_root: source.storage_dataset_root })) } } : setup;
    const result = await fetchJson(path("datasets/inspect"), { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(request) });
    if (!result.inspection_assignment_id) { setInspection(result.inspection); return; }
    setInspection({ status: "Inspecting files on " + request.node_name });
    for (let attempt = 0; attempt < 60; attempt++) {
      const checked = await fetchJson(path(`inspections/${result.inspection_assignment_id}`));
      if (checked.status === "applied") { setInspection(checked.inspection); return; }
      if (["failed", "superseded"].includes(checked.status)) throw new Error(checked.message || "Node inspection failed.");
      await new Promise((resolve) => setTimeout(resolve, 2000));
    }
    throw new Error("The node inspection is still pending. Retry after the node finishes its current assignments.");
  }
  const field = (label, key, placeholder = "") => <label className="training-field" key={key}>
    <span>{label}</span><input className="text-input" value={setup[key]} placeholder={placeholder}
      onChange={(event) => update({ [key]: event.target.value })} spellCheck="false" />
  </label>;
  const number = (label, key, min = 1) => <label className="training-field" key={key}>
    <span>{label}</span><input className="text-input" type="number" min={min} step={key === "learning_rate" ? "any" : 1}
      value={setup.training_config[key] ?? ""} onChange={(event) => configure({ [key]: Number(event.target.value) })} />
  </label>;

  function renderJobDetails() { return (<section className="training-details"><div className="card-row"><h4>{details.output_name || details.id}</h4><span className="tag">{details.phase}</span></div>
        <p className="list-detail">Heartbeat: {details.latest_heartbeat?.ts ? runTimeFormat.format(new Date(details.latest_heartbeat.ts * 1000)) : "Not received"}</p>
        {selectedKind !== "run" && <div className="training-actions">
          <button className="ghost-button" type="button" disabled={!canManage || controlBusy || !["queued", "running"].includes(details.status)} onClick={() => actControl(() => control(details, "stop"))}>Stop and save</button>
          <button className="ghost-button" type="button" disabled={!canManage || controlBusy || !["stopped", "failed"].includes(details.status)} onClick={() => actControl(() => control(details, "resume"))}>Resume</button>
          <button className="ghost-button" type="button" disabled={!canManage || controlBusy || activeStates.has(details.status)} onClick={() => actControl(() => control(details, "hide"))}>Hide</button>
          <button className="ghost-button danger-button" type="button" disabled={!canManage || controlBusy || activeStates.has(details.status)} onClick={() => {
            if (window.confirm("Delete this run's metadata? Model files and checkpoints are kept.")) actControl(() => control(details, "delete"));
          }}>Delete</button>
        </div>}
        {details.error_message && <p role="alert" className="training-error">{details.error_message}</p>}
        <RunProgress job={details} metrics={metrics} stage={selectedKind === "run"} />
        <RunActivity job={details} metrics={metrics} events={events} logs={logs} />
        <MixtureSummary job={details} metrics={metrics} events={events} />
        {details.result?.dataset_artifact && <section className="training-dataset-summary" aria-label="Prepared dataset result">
          <h4>Dataset ready</h4><strong>{details.result.dataset_artifact.version}</strong>
          <p className="list-detail">Stored on {details.result.dataset_artifact.storage_node_name}. Files and split checks passed.</p>
          <div className="training-table-wrap"><table><caption>Verified speech splits</caption><thead><tr><th>Split</th><th>Recordings</th><th>Hours</th><th>Vocabulary gaps</th></tr></thead>
            <tbody>{Object.entries(details.result.inspection?.splits || {}).flatMap(([split, item]) => Number.isFinite(item.rows) ? [[split, item]] : Object.entries(item).map(([source, stats]) => [`${split} · ${source}`, stats])).map(([name, item]) => <tr key={name}>
              <th scope="row">{name}</th><td>{item.rows?.toLocaleString()}</td><td>{item.hours?.toFixed(1)}</td><td>{Number.isFinite(item.oov_rate) ? `${(item.oov_rate * 100).toFixed(2)}%` : "Not measured"}</td>
            </tr>)}</tbody></table></div>
        </section>}
        {details.result?.storage_publication && <p className="list-detail" role="status">Output storage: {details.result.storage_publication.node_name} · {details.result.storage_publication.status}</p>}
        {metrics.some((item) => Number.isFinite(item.cached_audio_hours)) && <Chart title="Cached audio hours" data={metrics} metric="cached_audio_hours" />}
        {!["dataset_prepare", "ctc_cache", "ctc_evaluate"].includes(details.method) && <Chart title="Training loss" data={metrics} metric="loss" />}
        {Array.from(new Set(metrics.flatMap((item) => Object.keys(item).filter((key) => /^eval.*_(wer|cer)$/.test(key)))))
          .map((metric) => <Chart key={metric} title={metric.replaceAll("_", " ")} data={metrics} metric={metric} />)}
        <details><summary>Result and checkpoints</summary><pre>{JSON.stringify(details.result || { status: "No result yet", output_root: details.output_root }, null, 2)}</pre></details>

      </section>); }

  return <div className="training-workspace">
    {error && <div role="alert" className="training-error">{error}</div>}
    <nav className="training-view-nav" aria-label="Training workspace">
      <button type="button" className={`ghost-button ${view === "history" ? "is-current" : ""}`}
        aria-pressed={view === "history"} onClick={() => setView("history")}>History</button>
      <button type="button" className={`ghost-button ${view === "setup" ? "is-current" : ""}`}
        aria-pressed={view === "setup"} onClick={() => setView("setup")}>Job setup</button>
      <button type="button" className={`ghost-button ${view === "workflow" ? "is-current" : ""}`} aria-pressed={view === "workflow"} disabled={!canManage} title={!canManage ? "An administrator must grant the training_operator role to start training." : undefined} onClick={() => setView("workflow")}>New run</button>
    </nav>
    {!canManage && <p className="list-detail">Training history is read-only. An administrator must grant the training_operator role to start or change training.</p>}
    {view === "workflow" && <React.Suspense fallback={<p role="status">Loading workflow editor…</p>}><TrainingWorkflow canManage={canManage} canRegister={canRegister} fetchJson={fetchJson} path={path} nodes={nodes} jobs={jobs} models={models} observations={observations} onStarted={(id) => { openRun(id, "run"); refreshAll(); }} /></React.Suspense>}
    <section className="subpanel training-create" hidden={view !== "setup"}>
      <div className="subpanel-header"><div><div className="section-label">Train and evaluate</div>
        <h3>New training run</h3></div><span className="tag">{speech ? "Speech" : "Text"}</span></div>
      <fieldset className="training-form" disabled={!canManage || busy}>
      <nav className="training-stages" aria-label="Training setup">
        {stages.map((name, index) => <button key={name} type="button" className={`ghost-button ${stage === index ? "is-current" : ""}`}
          aria-current={stage === index ? "step" : undefined} onClick={() => setStage(index)}><span>{index + 1}</span>{name}</button>)}
      </nav>
      <div className="training-step">
        {stage === 0 && <>
          <label className="training-field"><span>Task</span><select className="text-input" value={setup.runner_profile}
            onChange={(event) => update(event.target.value === "hf-audio-ctc"
              ? { runner_profile: "hf-audio-ctc", method: "ctc_head", dataset_format: "speech_jsonl" }
              : event.target.value === "hf-audio-punct" ? { runner_profile: "hf-audio-punct", method: "punctuation_head", dataset_format: "punctuation_jsonl" }
              : { runner_profile: "hf-trl-sft", method: "sft_lora", dataset_format: "json" })}>
            <option value="hf-trl-sft">Text fine-tuning</option><option value="hf-audio-ctc">Speech recognition</option>
            <option value="hf-audio-punct">Speech punctuation and case</option></select></label>
          <label className="training-field"><span>Method</span><select className="text-input" value={setup.method}
            onChange={(event) => update({ method: event.target.value })}>
            {(punctuation ? [["punctuation_head", "Punctuation head · fixed word vectors"]] : speech ? [["ctc_head", "CTC reader · frozen encoder"], ["ctc_lora", "CTC reader + audio LoRA"], ["ctc_cache", "Prepare GPU feature cache"], ["ctc_evaluate", "Evaluate a speech package"]]
              : [["sft_lora", "LoRA"], ["sft_qlora", "QLoRA · 4-bit base model"]]).map(([value, label]) => <option key={value} value={value}>{label}</option>)}
          </select></label>
          <label className="training-field"><span>Preset</span><select className="text-input" value="" onChange={(event) => {
            const preset = presets.find((item) => item.id === event.target.value);
            if (preset) { update({ method: preset.method, runner_profile: preset.runner_profile,
              dataset_format: preset.dataset_format, training_config: { ...initialConfig, ...preset.training_config } });
              setAdvanced(JSON.stringify({ ...initialConfig, ...preset.training_config }, null, 2)); }
          }}><option value="">Choose a preset</option>{presets.filter((item) => item.runner_profile === setup.runner_profile)
            .map((item) => <option key={item.id} value={item.id}>{item.label}</option>)}</select></label>
          {speech && !punctuation && <label className="training-field"><span>Decoder</span><select className="text-input" value={setup.training_config.decoder || "subword"}
            onChange={(event) => configure({ decoder: event.target.value })}><option value="subword">Subword CTC</option>
            <option value="word_embeddings">Whole words · text embeddings</option></select></label>}
          <div className="training-field-grid">{number("Learning rate", "learning_rate", 0)}{number("Batch size per GPU", "per_device_train_batch_size")}
            {number("Gradient accumulation", "gradient_accumulation_steps")}{number("Epochs", "num_train_epochs")}
            {["sft_lora", "sft_qlora", "ctc_lora"].includes(setup.method) && <>{number("LoRA rank", "lora_r")}{number("LoRA alpha", "lora_alpha")}</>}
            {!speech && number("Maximum sequence length", "max_seq_length")}</div>
        </>}
        {stage === 1 && <>{nodeControl()}
          <label className="training-field"><span>Model Library</span><select className="text-input" value="" onChange={(event) => {
            const item = (models || []).find((model) => model.path === event.target.value);
            if (item) update({ base_model_path: item.path, model_id: item.model_id || "", node_name: item.node_name || setup.node_name });
          }}><option value="">Select a model or enter its path</option>{(models || []).filter((model) => !setup.node_name || model.node_name === setup.node_name)
            .map((model) => <option key={model.path} value={model.path}>{model.name || model.model_id || model.path}</option>)}</select></label>
          {field("Base model on the training node", "base_model_path", "/models/base-model")}
          {field("Model Library id (optional)", "model_id")}
          <p className="list-detail">Speech training requires pretrained audio encoder weights. Text training requires a Hugging Face causal language model.</p></>}
        {stage === 2 && <>
          {speech && <label className="training-field"><span>Dataset location</span><select className="text-input" value={datasetMode}
            onChange={(event) => { setDatasetMode(event.target.value); setDatasetVersion(null);
              configure({ dataset_artifact: undefined }); }}>
            <option value="local">Files on the training node</option><option value="storage">Version on a storage node</option>
          </select></label>}
          {speech && datasetMode === "storage" && <>
            <label className="training-field"><span>Verified dataset version</span><select className="text-input"
              value={datasetVersion?.jobId || ""} onChange={(event) => act(() => chooseDataset(event.target.value))}>
              <option value="">Select a completed preparation</option>{preparedJobs.map((job) =>
                <option key={job.id} value={job.id}>{job.output_name || job.id} · {job.node_name}</option>)}
            </select></label>
            {datasetVersion && <section className="training-dataset-summary" aria-label="Verified dataset">
              <strong>{datasetVersion.dataset_artifact.version}</strong>
              <span className="list-detail">Stored on {datasetVersion.dataset_artifact.storage_node_name} · checks passed</span>
              <dl><dt>Training audio</dt><dd>{(datasetVersion.inspection.splits?.train?.hours ?? Object.values(datasetVersion.inspection.splits?.train || {}).reduce((sum, source) => sum + (source.hours || 0), 0)).toFixed(1)} hours</dd>
                <dt>Vocabulary</dt><dd>{datasetVersion.inspection.word_count?.toLocaleString()} words</dd></dl>
            </section>}
            <MixtureSummary job={setup} onSourceChange={(index, values, featurePath) => {
              if (values) configure({ dataset_sources: setup.training_config.dataset_sources.map((source, current) => current === index ? { ...source, ...values } : source) });
              else {
                const paths = (setup.training_config.feature_cache_paths || setup.training_config.dataset_sources.map(() => ""))
                  .map((value, current) => current === index ? featurePath : value);
                configure({ feature_cache_paths: paths.some((value) => value.trim()) ? paths : undefined });
              }
            }} />
            <label className="training-field"><span>Working cache on the training node</span><input className="text-input"
              value={setup.training_config.dataset_root || ""} placeholder="/storage/training/dataset-cache/version"
              onChange={(event) => { configure({ dataset_root: event.target.value });
                setSetup((current) => ({ ...current, dataset_source: `${event.target.value}/prepared/${current.dataset_source.split("/").at(-1) || "train.jsonl"}` })); }} /></label>
            <p className="list-detail">NAIM transfers this version from storage and checks its files before training. The local copy is a working cache.</p>
            <details className="training-preparation"><summary>Prepare an English speech dataset</summary>
              <p className="list-detail">LibriSpeech 960 hours, separate evaluation sets and LibriTTS punctuation text. Download and file checks run on storage without a GPU.</p>
              <label className="training-field"><span>Storage node</span><select className="text-input" value={storageNode}
                onChange={(event) => { const node = event.target.value; setStorageNode(node);
                  const base = storageRoot(node); setPreparationRoot(base ? `${base}/training/datasets/${englishRecipe.version}` : ""); }}>
                <option value="">Select a storage node</option>{nodes.map((node) => <option key={node.value || node.node_name}
                  value={node.value || node.node_name}>{node.label || node.node_name}</option>)}
              </select></label>
              <label className="training-field"><span>Dataset directory on storage</span><input className="text-input" value={preparationRoot}
                onChange={(event) => setPreparationRoot(event.target.value)} placeholder="/storage/training/datasets/version" /></label>
              <button type="button" className="ghost-button" onClick={() => act(prepareDataset)}>Prepare dataset on storage</button>
            </details>
            <details className="training-preparation"><summary>Prepare a dataset mixture</summary>
              <label className="training-field"><span>Mixture storage node</span><select className="text-input" value={storageNode} onChange={(event) => setStorageNode(event.target.value)}>
                <option value="">Select a storage node</option>{nodes.map((node) => <option key={node.value || node.node_name} value={node.value || node.node_name}>{node.label || node.node_name}</option>)}
              </select></label>
              <p className="list-detail">Choose source versions on one storage node. Audio stays in its source version. Choose one source to supply the fixed dictionary.</p>
              <label className="training-field"><span>Add source version</span><select className="text-input" value="" onChange={(event) => act(() => addMixtureSource(event.target.value))}>
                <option value="">Select a source</option>{preparedJobs.filter((job) => !mixtureSources.some((source) => source.dataset_artifact.version === job.result?.dataset_artifact?.version))
                  .map((job) => <option key={job.id} value={job.id}>{job.output_name || job.id}</option>)}
              </select></label>
              {mixtureSources.map((source, index) => <fieldset key={index} className="training-mixture-source"><legend>{source.dataset_artifact.version}</legend>
                <div className="training-field-grid"><label className="training-field"><span>Source {index + 1} name</span><input className="text-input" value={source.name}
                  onChange={(event) => setMixtureSources((current) => current.map((item, position) => position === index ? { ...item, name: event.target.value } : item))} /></label>
                  <label className="training-field"><span>Source {index + 1} weight</span><input className="text-input" type="number" min="0.001" step="any" value={source.sampling_weight}
                    onChange={(event) => setMixtureSources((current) => current.map((item, position) => position === index ? { ...item, sampling_weight: Number(event.target.value) } : item))} /></label></div>
                {source.has_dictionary && <label className="training-compare"><input type="radio" name="mixture-dictionary" checked={source.vocabulary}
                  onChange={() => setMixtureSources((current) => current.map((item, position) => ({ ...item, vocabulary: position === index })))} />Use this dictionary</label>}
                <button className="ghost-button" type="button" aria-label={`Remove source ${index + 1}`} onClick={() => setMixtureSources((current) => {
                  const next = current.filter((_, position) => position !== index);
                  if (!next.some((item) => item.vocabulary)) { const first = next.findIndex((item) => item.has_dictionary); return next.map((item, position) => ({ ...item, vocabulary: position === first })); }
                  return next;
                })}>Remove</button>
              </fieldset>)}
              <label className="training-field"><span>Mixture version</span><input className="text-input" value={mixtureVersion} onChange={(event) => setMixtureVersion(event.target.value)} /></label>
              <label className="training-field"><span>Mixture directory on storage</span><input className="text-input" value={mixtureRoot} onChange={(event) => setMixtureRoot(event.target.value)} /></label>
              <button type="button" className="ghost-button" onClick={() => act(prepareMixture)}>Prepare mixture on storage</button>
            </details>
          </>}
          {field("Dataset manifest on the training node", "dataset_source", "/datasets/train.jsonl")}
          <label className="training-field"><span>Format</span><select className="text-input" value={setup.dataset_format}
            onChange={(event) => update({ dataset_format: event.target.value })}>
            {(punctuation ? ["punctuation_jsonl"] : speech ? ["speech_jsonl"] : ["json", "chat_messages"]).map((item) => <option key={item}>{item}</option>)}</select></label>
          {speech && datasetMode === "local" && <label className="training-field"><span>Audio dataset root</span><input className="text-input"
            value={setup.training_config.dataset_root || ""} onChange={(event) => configure({ dataset_root: event.target.value })} /></label>}
          {speech && <label className="training-field"><span>Validation manifest on the training node</span><input className="text-input"
            placeholder="validation.jsonl beside the training manifest" value={setup.training_config.validation_source || ""}
            onChange={(event) => configure({ validation_source: event.target.value })} /></label>}
          {speech && <details className="training-preparation"><summary>{punctuation ? "Word vectors" : "Reader and GPU feature cache"}</summary>
            {!punctuation && <>
            <label className="training-field"><span>Audio features</span><select className="text-input" value={setup.training_config.audio_feature_layer || "projected"}
              onChange={(event) => configure({ audio_feature_layer: event.target.value })}>
              <option value="last_audio_layer">Last audio layer · before projection</option><option value="projected">Projected features · baseline</option>
            </select></label>
            {number("Reader layers (0 for pointwise baseline)", "reader_layers", 0)}
            {number("Reader width", "reader_hidden_size")}
            {number("Attention heads", "reader_attention_heads")}
            </>}
            {(punctuation ? [["Vocabulary directory", "vocabulary_root"]] : [["Feature cache directory", "feature_cache_path"], ["Vocabulary directory", "vocabulary_root"]]).map(([label, key]) =>
              <label key={key} className="training-field"><span>{label}</span><input className="text-input" value={setup.training_config[key] || ""}
                onChange={(event) => configure({ [key]: event.target.value })} /></label>)}
          </details>}
          <button type="button" className="ghost-button" disabled={busy} onClick={() => act(inspectOnNode)}>Inspect dataset</button>
          {inspection && <div className="training-checks"><strong>Dataset inspection</strong><pre>{JSON.stringify(inspection, null, 2)}</pre></div>}
          <p className="list-detail">Training and validation must use separate recordings. Node file checks run before training starts.</p>
        </>}
        {stage === 3 && <>
          {nodeControl()}
          <fieldset className="training-gpus"><legend>GPUs · distributed training when two or more are selected</legend>
            {devices.map((gpu) => { const id = String(gpu.index); return <label className="training-gpu" key={id}>
              <input type="checkbox" checked={setup.training_config.gpu_ids?.includes(id) || false}
                onChange={(event) => configure({ gpu_ids: event.target.checked ? [...(setup.training_config.gpu_ids || []), id] : setup.training_config.gpu_ids.filter((value) => value !== id) })} />
              <span><strong>GPU {gpu.index} · {gpu.name || "NVIDIA"}</strong><span className="list-detail">{gpu.free_vram_mb ?? "Unknown"} MiB free · {gpu.utilization_percent ?? "Unknown"}% use</span></span>
            </label>; })}
            {!devices.length && <p className="list-detail">GPU telemetry is unavailable. Enter explicit GPU UUIDs in the advanced settings; the node will verify them before launch.</p>}
          </fieldset>
          {number("Maximum run time (seconds)", "max_runtime_seconds")}
          {speech && number("GPU budget (hours)", "gpu_budget_hours", 0)}
          <p className="list-detail">GPU-hours = elapsed hours × selected GPU count. Each GPU holds a full model replica. Other GPUs remain unavailable to this run.</p>
          {field("Output directory on the training node", "output_root", "/storage/training-runs/run-name")}
          <label className="training-field"><span>Store completed outputs on</span><select className="text-input"
            value={setup.training_config.storage_publication?.node_name || ""} onChange={(event) => configure({
              storage_publication: event.target.value ? { node_name: event.target.value,
                relative_root: setup.training_config.storage_publication?.relative_root || "training/outputs" } : undefined })}>
            <option value="">Keep on the training node</option>{nodes.filter((node) => (node.value || node.node_name) !== setup.node_name).map((node) =>
              <option key={node.value || node.node_name} value={node.value || node.node_name}>{node.label || node.node_name}</option>)}
          </select></label>
          {setup.training_config.storage_publication && <p className="list-detail">NAIM releases the GPU, then verifies the output archive on the selected storage node.</p>}
        </>}
        {stage === 4 && <>
          {field("Run name", "output_name")}
          <dl className="training-summary"><dt>Method</dt><dd>{setup.method}</dd><dt>Node</dt><dd>{setup.node_name || "Not selected"}</dd>
            <dt>GPUs</dt><dd>{setup.training_config.gpu_ids?.join(", ") || "Not selected"}</dd><dt>Time limit</dt><dd>{setup.training_config.max_runtime_seconds}s</dd></dl>
          <details className="training-advanced"><summary>Advanced settings</summary>
            <label className="training-field"><span>Training config JSON</span><textarea className="editor-textarea" rows={10} value={advanced} onChange={(event) => setAdvanced(event.target.value)} /></label>
            <button type="button" className="ghost-button" onClick={() => act(async () => {
              const config = JSON.parse(advanced); if (!config || Array.isArray(config) || typeof config !== "object") throw new Error("Settings must be a JSON object.");
              update({ training_config: config });
            })}>Apply settings</button>
          </details>
          {preflight && <div className="training-checks" role="status"><strong>{preflight.ok ? "Controller checks passed" : "Resolve these checks"}</strong>
            {(preflight.checks || []).map((item, index) => <p key={index}><span className={`tag ${item.severity === "error" ? "is-critical" : ""}`}>{item.severity}</span> {item.message}</p>)}</div>}
          <div className="training-actions"><button type="button" className="ghost-button" disabled={busy} onClick={() => act(check)}>Check setup</button>
            <button type="button" className="ghost-button" disabled={busy} onClick={() => act(() => queue(true))}>Check launch only</button>
            <button type="button" className="ghost-button warning-button" disabled={busy} onClick={() => act(() => queue(false))}>{busy ? "Working…" : "Start training"}</button></div>
          <p className="list-detail">Check launch only does not train weights or create a usable model.</p>
        </>}
      </div>
      <div className="training-actions"><button type="button" className="ghost-button" disabled={stage === 0} onClick={() => setStage(stage - 1)}>Back</button>
        <span className="list-detail" role="status">Step {stage + 1} of {stages.length}</span>
        <button type="button" className="ghost-button" disabled={stage === stages.length - 1} onClick={() => setStage(stage + 1)}>Next</button></div>
      </fieldset>
    </section>
    <section className="subpanel training-runs" hidden={view !== "history"}><div className="subpanel-header"><div><div className="section-label">History</div><h3>Training runs</h3></div>
      <span className="tag">{runs.filter((job) => activeStates.has(job.status)).length} active</span></div>
      {setupRun && <p className="list-detail">Dataset preparation belongs to your current run. Open New run to complete its training setup.</p>}
      <div className="training-run-filters">
        <label className="training-field"><span>Search runs</span><input type="search" className="text-input"
          value={runSearch} placeholder="Run name or ID" onChange={(event) => setRunSearch(event.target.value)} /></label>
        <fieldset className="training-status-filters"><legend>Status</legend>
          <label><input type="checkbox" checked={allStatuses}
            ref={(input) => { if (input) input.indeterminate = !allStatuses && statusFilter.length > 0; }}
            onChange={(event) => setStatusFilter(event.target.checked ? null : [])} />All</label>
          {availableStatuses.map((status) => <label key={status}><input type="checkbox"
            checked={statusFilter === null || statusFilter.includes(status)} onChange={(event) => {
              const current = statusFilter ?? availableStatuses;
              setStatusFilter(event.target.checked ? [...current, status] : current.filter((value) => value !== status));
            }} />{status.charAt(0).toUpperCase() + status.slice(1)}</label>)}
        </fieldset>
        <span className="list-detail" role="status">{visibleJobs.length} of {runs.length} runs</span>
      </div>
      {!runs.length && <p className="list-detail">No training runs. Set up a model and dataset to start.</p>}
      {runs.length > 0 && !visibleJobs.length && <p className="list-detail">No runs match these filters.</p>}
      <div className="training-run-list">{visibleJobs.map((job) => <article className={`list-card ${selected === job.id ? "is-selected" : ""}`} key={job.id}>
        <button type="button" className="training-run-open" onClick={() => openRun(job.id, job.kind)}><strong>{job.output_name || job.id}</strong>
          <span className={`tag ${job.status === "failed" ? "is-critical" : ""}`}>{job.status}</span><span className="list-detail">{job.kind === "run" ? `${job.completed_stages} / ${job.total_stages} stages` : `${job.method} · ${job.node_name || "No node"}`}</span></button>
        {<label className="training-compare"><input type="checkbox" checked={compare.includes(job.id)} onChange={(event) => setCompare(event.target.checked ? [...compare, job.id] : compare.filter((id) => id !== job.id))} />Compare</label>}
      </article>)}</div>
      {runDetails?.graph && <React.Suspense fallback={<p role="status">Loading run workflow…</p>}><TrainingWorkflow key={runDetails.id} canManage={canManage} canRegister={canRegister} runId={runDetails.id} fetchJson={fetchJson} path={path} nodes={nodes} jobs={jobs} models={models} observations={observations} /></React.Suspense>}
      {runDetails && !runDetails.graph && <section className="training-cycle" aria-label="Training cycle">
        <div className="card-row"><h4>{runDetails.output_name}</h4><span className="tag">{runDetails.status}</span></div>
        <p className="list-detail">{runDetails.completed_stages} of {runDetails.total_stages} stages completed. Stages have different durations.</p>
        <progress className="model-job-progress-bar" value={runDetails.completed_stages} max={runDetails.total_stages}
          aria-label="Completed stages" aria-valuetext={`${runDetails.completed_stages} of ${runDetails.total_stages} stages completed`} />
        <p className="list-detail">Wall time: {Math.max(0, (new Date(runDetails.finished_at ? `${runDetails.finished_at.replace(" ", "T")}Z` : Date.now()) - new Date(`${runDetails.created_at.replace(" ", "T")}Z`)) / 3600000).toFixed(2)} h</p>
        <p className="list-detail">Started: {new Date(`${runDetails.created_at.replace(" ", "T")}Z`).toLocaleString(undefined, { hourCycle: "h23" })} · {runDetails.phase}</p>
        <div className="training-actions">
          {runDetails.stages.some((item) => item.key === "training" && !item.job_ids.length) && <button className="ghost-button" type="button"
            onClick={() => { setSetupRun(runDetails.id); setView("setup"); }}>Continue setup</button>}
          <button className="ghost-button" type="button" disabled={!canManage || controlBusy || (!runDetails.has_active_stages && !["queued", "running", "stopping"].includes(runDetails.status))} onClick={() => actControl(() => control(runDetails, "stop"))}>Stop and save</button>
          <button className="ghost-button" type="button" disabled={!canManage || controlBusy || !["stopped", "failed"].includes(runDetails.status)} onClick={() => actControl(() => control(runDetails, "resume"))}>Resume</button>
          <button className="ghost-button" type="button" disabled={!canManage || controlBusy || runDetails.has_active_stages || activeStates.has(runDetails.status)} onClick={() => actControl(() => control(runDetails, "hide"))}>Hide</button>
        </div>
        {runDetails.error_message && <p role="alert" className="training-error">{runDetails.error_message}</p>}
        <ol className="training-stage-list">{runDetails.stages.map((item, index) => <li key={item.key}>
          <button className="training-stage-open" type="button" aria-expanded={stageKey === item.key} aria-controls={`training-stage-${index}`}
            onClick={() => { setSelectedStage(stageKey === item.key ? "" : item.key); setSelectedAttempt(""); }}>
            <span className="training-stage-number" aria-hidden="true">{index + 1}</span><span><strong>{item.label}</strong>
              <span className="list-detail">{item.reused ? "Reused · " : ""}{item.job?.phase || (item.manual ? "Device validation" : item.job_id ? "Planned execution" : "Waiting for setup")}</span></span>
            <span className={`tag ${item.status === "failed" ? "is-critical" : ""}`}>{item.status.replaceAll("_", " ")}</span>
          </button>
          <div id={`training-stage-${index}`} hidden={stageKey !== item.key}>
            {stageKey === item.key && <>
              {item.job_ids.length > 1 && <label className="training-field"><span>Execution attempt</span><select className="text-input" value={selectedAttempt || item.job_id}
                onChange={(event) => { setSelectedStage(item.key); setSelectedAttempt(event.target.value); }}>{item.job_ids.map((id, attempt) => <option key={id} value={id}>{attempt + 1} · {id}</option>)}</select></label>}
              {item.job || selectedAttempt ? (details?.id === selectedJob ? renderJobDetails() : <p className="list-detail">Loading stage logs…</p>) : <p className="list-detail">{item.manual ? "Checks run on the target device. Results appear here when recorded." : "This stage has not started."}</p>}
              {item.result && <pre className="training-live-log" tabIndex={0}>{JSON.stringify(item.result, null, 2)}</pre>}
            </>}
          </div>
        </li>)}</ol>
      </section>}
      {selectedKind !== "run" && details && renderJobDetails()}
    </section>
    {view === "history" && comparisons.length > 0 && <section className="subpanel training-comparison"><h3>Compare experiments</h3>
      <p className="list-detail">Quality results require the same dataset version and split. Device speed also requires the same node.</p>
      <div className="table-wrap"><table><thead><tr><th>Experiment</th><th>GPU-hours</th><th>Evaluation</th><th>Dataset version</th><th>Comparable</th></tr></thead><tbody>{comparisons.map((run, index) => {
        const reports = run.stages ? run.stages.map((stage) => stage.result || stage.job?.result).filter((result) => result?.evaluation) : [run.result || {}];
        const reference = comparisons[0].stages?.map((stage) => stage.result).find((result) => result?.dataset_manifest_sha256);
        const compatible = index === 0 || reports.some((result) => result.dataset_manifest_sha256 && result.dataset_manifest_sha256 === reference?.dataset_manifest_sha256 && result.split === reference.split);
        return <tr key={run.id}><th scope="row">{run.output_name || run.id}</th><td>{Number.isFinite(run.budget?.used_hours) ? run.budget.used_hours.toFixed(3) : "—"}</td><td>{reports.map((result, i) => <div key={i}>{result.evaluation?.languages ? Object.entries(result.evaluation.languages).map(([lang, metrics]) => <p key={lang}>{lang}: WER {(metrics.wer * 100).toFixed(2)}% · CER {(metrics.cer * 100).toFixed(2)}% · median {metrics.latency_p50_seconds?.toFixed(3) ?? "—"} s</p>) : Number.isFinite(result.evaluation?.loss) ? `Loss ${result.evaluation.loss.toFixed(4)}` : "No common evaluation"}</div>)}</td><td>{reports.map((r) => r.dataset_manifest_sha256?.slice(0, 12)).filter(Boolean).join(", ") || "Not recorded"}</td><td>{compatible ? index === 0 ? "Reference" : "Matching quality inputs; check device" : "Inputs differ or are not recorded"}</td></tr>;
      })}</tbody></table></div></section>}
  </div>;
}
