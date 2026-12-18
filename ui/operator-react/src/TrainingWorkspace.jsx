import React, { useCallback, useEffect, useRef, useState } from "react";
import { CartesianGrid, Line, LineChart, ResponsiveContainer, Tooltip, XAxis, YAxis } from "recharts";
import { trainingPreparation } from "./trainingPreparation.js";
const TrainingWorkflow = React.lazy(() => import("./TrainingWorkflow.jsx"));

const runTimeFormat = new Intl.DateTimeFormat(undefined, { hour: "2-digit", minute: "2-digit", second: "2-digit", hourCycle: "h23" });
const activeStates = new Set(["queued", "running", "stopping"]);
const runStates = ["queued", "running", "stopping", "stopped", "completed", "failed"];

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

export function RunProgress({ job, metrics, events = [], stage = false }) {
  const label = stage ? "Stage progress" : "Run progress";
  const latest = metrics.at(-1);
  const preparation = trainingPreparation(job, metrics, events);
  const result = activeStates.has(job.status) ? null : job.result;
  const elapsed = result?.elapsed_seconds ?? latest?.elapsed_seconds;
  const step = result?.step ?? latest?.step;
  const limit = job.training_config?.max_runtime_seconds;
  const timePercent = !preparation && Number.isFinite(elapsed) && limit > 0 ? 100 * elapsed / limit : 0;
  const stepPercent = Number.isFinite(latest?.progress_percent) ? latest.progress_percent : 0;
  const recordingPercent = Number.isFinite(latest?.cached_recordings) && latest?.total_recordings > 0 ?
    100 * latest.cached_recordings / latest.total_recordings : null;
  const completed = job.status === "completed";
  const archive = activeStates.has(job.status) && job.assignment_progress?.phase === "verifying-input-archive" ? job.assignment_progress : null;
  const archivePercent = archive?.bytes_total > 0 ? 100 * archive.bytes_done / archive.bytes_total : null;
  const publication = activeStates.has(job.status) && job.assignment_progress?.phase === "publishing" ? job.assignment_progress : null;
  const publicationPercent = publication?.bytes_total > 0 ? 100 * publication.bytes_done / publication.bytes_total :
    publication?.files_total > 0 ? 100 * publication.files_done / publication.files_total : null;
  const inputPercent = preparation?.bytesTotal > 0 && Number.isFinite(preparation.bytesDone) ? 100 * preparation.bytesDone / preparation.bytesTotal : preparation?.filesTotal > 0 && Number.isFinite(preparation.filesDone) ? 100 * preparation.filesDone / preparation.filesTotal : null;
  const hasProgress = completed || publicationPercent !== null || archivePercent !== null || inputPercent !== null || recordingPercent !== null || (!preparation && (Number.isFinite(latest?.progress_percent) || (Number.isFinite(elapsed) && limit > 0)));
  const percent = Math.min(100, Math.max(0, completed ? 100 : publicationPercent ?? archivePercent ?? inputPercent ?? recordingPercent ?? Math.max(timePercent, stepPercent)));
  const basis = completed ? (stage ? "Stage completed" : "Run completed") : publicationPercent !== null ? "of output files saved and checked" : archivePercent !== null ? "of input archive checked" : inputPercent !== null ? (preparation.file ? "of the current file checked" : "of reported inputs checked") : recordingPercent !== null ? "of reported recordings" : timePercent >= stepPercent && limit > 0 ? "of the time limit" : "of planned steps";
  const duration = (seconds) => {
    if (!Number.isFinite(seconds)) return "—";
    const value = Math.max(0, Math.floor(seconds));
    return [Math.floor(value / 3600), Math.floor(value / 60) % 60, value % 60]
      .map((part) => String(part).padStart(2, "0")).join(":");
  };
  return <section className="training-dataset-summary training-run-progress" aria-label={label}>
    {preparation && <p role="status">{preparation.title}{preparation.file ? ` · ${preparation.file}` : ""}</p>}
    <div className="card-row"><h4>{label}</h4><span className="list-detail">{!hasProgress ? "Work total not reported" : completed ? basis : `${percent.toFixed(1)}% ${basis}`}</span></div>
    {hasProgress ? <progress className="model-job-progress-bar" max="100" value={percent}
      aria-label={stage ? "Training stage progress" : "Training run progress"} aria-valuetext={completed ? basis : `${percent.toFixed(1)}% ${basis}`} />
      : <progress className="model-job-progress-bar" aria-label={stage ? "Training stage activity" : "Training run activity"} />}
    <dl className="training-run-stats">
      {preparation ? <>
        <div><dt>Action wall time</dt><dd>{duration(preparation.elapsed)}</dd></div>
        <div><dt>Executor time</dt><dd>{duration(elapsed)}</dd></div>
        {preparation.filesTotal > 0 && <div><dt>Files prepared</dt><dd>{Number(preparation.filesDone || 0).toLocaleString()} / {preparation.filesTotal.toLocaleString()}</dd></div>}
      </> : publication ? <>
        <div><dt>Publication time</dt><dd>{duration(publication.publication_elapsed_seconds)}</dd></div>
        <div><dt>Compute time</dt><dd>{duration(job.result?.elapsed_seconds ?? elapsed)}</dd></div>
      </> : <>
        <div><dt>Elapsed</dt><dd>{duration(elapsed)}</dd></div>
        <div><dt>Time limit</dt><dd>{limit > 0 ? duration(limit) : "None"}</dd></div>
        <div><dt>Step</dt><dd>{Number.isFinite(step) ? step.toLocaleString() : "—"}</dd></div>
      </>}
    </dl>
  </section>;
}

export function RunActivity({ job, metrics, events, logs }) {
  const latest = activeStates.has(job.status) ? events.at(-1) : null;
  const preparation = trainingPreparation(job, metrics, events);
  const inputScale = preparation?.phase === "verifying-input-archive" ? 3 : 2;
  const inputDigits = inputScale === 3 ? 2 : 1;
  const publication = activeStates.has(job.status) && job.assignment_progress?.phase === "publishing" ? job.assignment_progress : null;
  const measured = Object.assign({}, ...metrics);
  const timeline = [...logs.map((item) => ({ ...item, stream: "log" })),
    ...events.map((item) => ({ ...item, stream: "event" })),
    ...metrics.map((item) => ({ ...item, stream: "metric" }))]
    .sort((a, b) => (a.sequence || 0) - (b.sequence || 0)).slice(-2000);
  return <section className="training-live-activity" aria-label="Run activity">
    <h4>Current activity</h4>
    <p className="list-detail">{preparation ? `${preparation.title}${preparation.detail ? ` · ${preparation.detail}` : ""}` : publication ? "Saving checked results to storage" : <>{latest?.phase || job.phase}{latest?.file ? ` · ${latest.file}` : ""}</>}</p>
    <dl className="training-run-stats">
      {publication && <>
        <div><dt>Files saved and checked</dt><dd>{Number(publication.files_done || 0).toLocaleString()} / {Number.isFinite(publication.files_total) ? publication.files_total.toLocaleString() : "—"}</dd></div>
        <div><dt>Data saved and checked</dt><dd>{(Number(publication.bytes_done || 0) / 1024 ** 3).toFixed(2)} / {Number.isFinite(publication.bytes_total) ? (publication.bytes_total / 1024 ** 3).toFixed(2) : "—"} GiB</dd></div>
        <div><dt>Reused files</dt><dd>{Number(publication.reused_payload_files || 0).toLocaleString()}</dd></div>
        <div><dt>Transfer speed</dt><dd>{Number.isFinite(publication.transfer_bytes_per_second) ? `${(publication.transfer_bytes_per_second / 1024 ** 2).toFixed(1)} MiB/s` : "Measuring"}</dd></div>
        <div><dt>Active batches</dt><dd>{Number(publication.active_batches || 0)}</dd></div>
      </>}
      {preparation && Number.isFinite(preparation.bytesDone) && preparation.bytesTotal > 0 && <div><dt>{inputScale === 3 ? "Input archive checked" : preparation.file ? "Current file checked" : "Inputs checked"}</dt><dd>{(preparation.bytesDone / 1024 ** inputScale).toFixed(inputDigits)} / {(preparation.bytesTotal / 1024 ** inputScale).toFixed(inputDigits)} {inputScale === 3 ? "GiB" : "MiB"}</dd></div>}
      {[["Prepared recordings", "prepared_recordings"], ["Cached recordings", "cached_recordings"],
        ["Cached audio hours", "cached_audio_hours"], ["Processed rows", "processed_rows"]]
        .filter(([, key]) => Number.isFinite(measured[key])).map(([label, key]) =>
          <div key={key}><dt>{label}</dt><dd>{measured[key].toLocaleString()}</dd></div>)}
      {!preparation && (latest?.phase || job.phase || "").startsWith("verifying") && Number.isFinite(measured.verification_file_bytes) && <div><dt>File verification</dt><dd>{(measured.verification_file_bytes / 1024 ** 2).toFixed(1)} / {(measured.verification_file_total_bytes / 1024 ** 2).toFixed(1)} MiB<span className="list-detail"> · {measured.verification_file}</span></dd></div>}
      {latest?.phase === "downloading" && Number.isFinite(measured.download_bytes) && <div><dt>File download</dt><dd>{(measured.download_bytes / 1024 ** 2).toFixed(1)}
        {measured.download_total_bytes > 0 ? ` / ${(measured.download_total_bytes / 1024 ** 2).toFixed(1)}` : ""} MiB</dd></div>}
      {Number.isFinite(measured.source_file_index) && <div><dt>Source file</dt><dd>{measured.source_file_index} / {measured.source_file_count}</dd></div>}
      <div><dt>Last progress update</dt><dd>{(publication?.ts ?? timeline.at(-1)?.ts) ? runTimeFormat.format(new Date((publication?.ts ?? timeline.at(-1).ts) * 1000)) : "Waiting"}</dd></div>
    </dl>
    <details open><summary>Logs ({timeline.length})</summary><pre className="training-live-log" tabIndex={0} aria-label="Run log">{timeline.map((item) => {
      const { job_id, attempt, ts, sequence, source_offset, event_kind, kind, stream, ...values } = item;
      const time = ts ? runTimeFormat.format(new Date(ts * 1000)) : "";
      return `${time} [${stream}] ${JSON.stringify(values)}`;
    }).join("\n") || "Waiting for progress from the node."}</pre></details>
  </section>;
}

export function MixtureSummary({ job, metrics = [], events = [] }) {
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
    <dl className="training-run-stats"><div><dt>Selected checkpoint</dt><dd>{selected === 0 ? "Original reader" : Number.isFinite(selected) ? `Step ${selected.toLocaleString()}` : "Pending"}</dd></div>
      <div><dt>GPU budget used</dt><dd>{Number.isFinite(used) ? used.toFixed(3) : "—"}{limit > 0 ? ` / ${limit} h` : " h"}</dd></div></dl>
    {selection?.last_feasible === false && <p className="list-detail">The latest checkpoint exceeds a quality limit. The selected checkpoint is kept.</p>}
  </section>;
}

export default function TrainingWorkspace({ canManage = true, canRegister = false, userId, jobs, nodes, models, observations, fetchJson, path, refreshJobs, onViewChange }) {
  const [view, setView] = useState("history");
  useEffect(() => { onViewChange?.(view); return () => onViewChange?.("history"); }, [view, onViewChange]);
  const [controlBusy, setControlBusy] = useState(false);
  const [error, setError] = useState("");
  const [readErrors, setReadErrors] = useState({});
  const [selected, setSelected] = useState(() => new URLSearchParams(window.location.search).get("run") || "");
  const [selectedKind, setSelectedKind] = useState(() => new URLSearchParams(window.location.search).has("run") ? "run" : "job");
  const [runs, setRuns] = useState([]);
  const [historyLoaded, setHistoryLoaded] = useState(false);
  const [runDetails, setRunDetails] = useState(null);
  const runPanel = useRef(null);
  const revealRun = useCallback(() => {
    const panel = runPanel.current;
    // The reveal runs one frame after the run loads. Keep the focus if the operator already moved it into the run.
    if (!panel || panel.contains(document.activeElement)) return;
    panel.focus({ preventScroll: true });
    panel.scrollIntoView({ block: "start" });
  }, []);
  useEffect(() => {
    if (view !== "history" || !runDetails || runDetails.graph) return;
    const frame = requestAnimationFrame(revealRun);
    return () => cancelAnimationFrame(frame);
  }, [view, runDetails?.id, revealRun]);
  const [selectedStage, setSelectedStage] = useState(null);
  const [selectedAttempt, setSelectedAttempt] = useState("");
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
    const response = await fetchJson(path("runs?view=summary"));
    setRuns(response.runs || []);
    setHistoryLoaded(true);
  }
  async function refreshAll() { await Promise.all([refreshJobs(), refreshHistory()]); }
  const [details, setDetails] = useState(null);
  const [metrics, setMetrics] = useState([]);
  const [logs, setLogs] = useState([]);
  const [events, setEvents] = useState([]);
  const cursors = useRef({ metrics: 0, logs: 0, events: 0 });
  const [compare, setCompare] = useState([]);
  const [comparisons, setComparisons] = useState([]);
  async function actControl(callback) {
    setControlBusy(true); setError("");
    try { await callback(); } catch (failure) { setError(failure.message || String(failure)); }
    finally { setControlBusy(false); }
  }
  // The controller applies the same rule to each change.
  const canControl = (item) => canManage && (canRegister || (userId > 0 && item?.owner_user_id === userId));

  async function control(job, action) {
    await fetchJson(path(`${job.kind === "run" ? "runs" : "jobs"}/${encodeURIComponent(job.id)}${action === "delete" ? "" : `/${action}`}`),
      { method: action === "delete" ? "DELETE" : "POST", headers: { "Content-Type": "application/json" }, body: action === "delete" ? undefined : "{}" });
    if (action === "delete") setSelected("");
    await refreshAll();
  }

  useEffect(() => {
    if (view !== "history") return;
    let live = true;
    let polling = false;
    const controller = new AbortController();
    async function poll() {
      if (polling) return;
      polling = true;
      try {
        const history = await fetchJson(path("runs?view=summary"), { signal: controller.signal });
        if (live) { setRuns(history.runs || []); setHistoryLoaded(true); setReadErrors(current => ({ ...current, history: "" })); }
      } catch (failure) { if (live) setReadErrors(current => ({ ...current, history: failure.message })); }
      finally { polling = false; }
    }
    poll(); const timer = setInterval(poll, 5000);
    return () => { live = false; clearInterval(timer); controller.abort(); };
  }, [view, fetchJson, path]);

  useEffect(() => {
    if (view !== "history" || !selected || selectedKind !== "run") return;
    let live = true;
    let timer;
    const controller = new AbortController();
    async function poll() {
      try {
        const detail = await fetchJson(path(`runs/${encodeURIComponent(selected)}/snapshot`), { signal: controller.signal });
        if (!live) return;
        setRunDetails(detail.run);
        setReadErrors(current => ({ ...current, run: "" }));
        // Graph runs have their own snapshot stream. Legacy cycles still poll.
        if (!detail.run.graph) timer = setTimeout(poll, 5000);
      } catch (failure) {
        if (!live) return;
        setReadErrors(current => ({ ...current, run: failure.message }));
        if (!failure.status || failure.status >= 500) timer = setTimeout(poll, 5000);
      }
    }
    setReadErrors(current => ({ ...current, run: "" }));
    poll();
    return () => { live = false; clearTimeout(timer); controller.abort(); };
  }, [view, selected, selectedKind, fetchJson, path]);

  const stageKey = selectedStage ?? runDetails?.stages.find((item) => ["running", "stopping"].includes(item.status))?.key
    ?? runDetails?.stages.find((item) => item.status === "awaiting_review")?.key
    ?? runDetails?.stages.find((item) => !["completed", "skipped"].includes(item.status))?.key
    ?? runDetails?.stages.at(-1)?.key;
  const currentStage = runDetails?.stages.find((item) => item.key === stageKey);
  const selectedJob = runDetails?.graph ? "" : selectedKind === "run" ? (currentStage?.job_ids.includes(selectedAttempt) ? selectedAttempt : currentStage?.job?.id) || "" : selected;

  useEffect(() => {
    if (view !== "history") return;
    if (!selectedJob) { setDetails(null); setReadErrors(current => ({ ...current, activity: "" })); return; }
    let live = true;
    let polling = false;
    const controller = new AbortController();
    cursors.current = { metrics: 0, logs: 0, events: 0 };
    setMetrics([]); setLogs([]); setEvents([]); setDetails(null);
    async function poll() {
      if (polling) return;
      polling = true;
      try {
        const root = `jobs/${encodeURIComponent(selectedJob)}`;
        const [job, measured, recorded, activity] = await Promise.all([
          fetchJson(path(root), { signal: controller.signal }), fetchJson(path(`${root}/metrics?limit=200&${cursors.current.metrics ? `after=${cursors.current.metrics}` : "mode=sample"}`), { signal: controller.signal }),
          fetchJson(path(`${root}/logs?limit=200&${cursors.current.logs ? `after=${cursors.current.logs}` : "mode=tail"}`), { signal: controller.signal }), fetchJson(path(`${root}/events?limit=200&${cursors.current.events ? `after=${cursors.current.events}` : "mode=tail"}`), { signal: controller.signal })]);
        if (!live) return;
        setDetails(job.job);
        setReadErrors(current => ({ ...current, activity: "" }));
        for (const [stream, response, setter] of [["metrics", measured, setMetrics], ["logs", recorded, setLogs], ["events", activity, setEvents]]) {
          const items = response.events || [];
          if (items.length) cursors.current[stream] = items.at(-1).sequence;
          setter((current) => [...current, ...items.map((item) => ({ ...item.payload, sequence: item.sequence }))].slice(-2000));
        }
      } catch (failure) { if (live) setReadErrors(current => ({ ...current, activity: failure.message })); }
      finally { polling = false; }
    }
    poll(); const timer = setInterval(poll, 5000);
    return () => { live = false; clearInterval(timer); controller.abort(); };
  }, [view, selectedJob, fetchJson, path]);

  useEffect(() => {
    let live = true;
    Promise.all(compare.map((id) => fetchJson(path(runs.find((r) => r.id === id)?.kind === "run" ? `runs/${encodeURIComponent(id)}/results` : `jobs/${encodeURIComponent(id)}`))))
      .then((results) => { if (live) setComparisons(results.map((item) => item.run || item.job)); })
      .catch((failure) => { if (live) setError(failure.message); });
    return () => { live = false; };
  }, [compare, jobs, fetchJson, path]);

  const ownerNotice = (item) => canManage && !canControl(item)
    && <p className="list-detail">Only the owner of this {item.kind === "run" ? "run" : "job"} or an administrator can change it.</p>;

  function renderJobDetails() { return (<section className="training-details"><div className="card-row"><h4>{details.output_name || details.id}</h4><span className="tag">{details.phase}</span></div>
        <p className="list-detail">Heartbeat: {details.latest_heartbeat?.ts ? runTimeFormat.format(new Date(details.latest_heartbeat.ts * 1000)) : "Not received"}</p>
        {selectedKind !== "run" && <div className="training-actions">
          <button className="ghost-button" type="button" disabled={!canControl(details) || controlBusy || !["queued", "running"].includes(details.status)} onClick={() => actControl(() => control(details, "stop"))}>Stop and save</button>
          <button className="ghost-button" type="button" disabled={!canControl(details) || controlBusy || !["stopped", "failed"].includes(details.status)} onClick={() => actControl(() => control(details, "resume"))}>Resume</button>
          <button className="ghost-button" type="button" disabled={!canControl(details) || controlBusy || activeStates.has(details.status)} onClick={() => actControl(() => control(details, "hide"))}>Hide</button>
          <button className="ghost-button danger-button" type="button" disabled={!canControl(details) || controlBusy || activeStates.has(details.status)} onClick={() => {
            if (window.confirm("Delete this run's metadata? Model files and checkpoints are kept.")) actControl(() => control(details, "delete"));
          }}>Delete</button>
        </div>}
        {selectedKind !== "run" && ownerNotice(details)}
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
    {Object.entries(readErrors).filter(([, message]) => message).map(([scope, message]) =>
      <div key={scope} role="alert" className="training-error">{scope === "history" ? "Training history" : scope === "run" ? "Run details" : "Run activity"}: {message}</div>)}
    <nav className="training-view-nav" aria-label="Training workspace">
      <button type="button" className={`ghost-button ${view === "history" ? "is-current" : ""}`}
        aria-pressed={view === "history"} onClick={() => setView("history")}>History</button>
      <button type="button" className={`ghost-button ${view === "workflow" ? "is-current" : ""}`} aria-pressed={view === "workflow"} disabled={!canManage} title={!canManage ? "An administrator must grant the training_operator role to start training." : undefined} onClick={() => setView("workflow")}>New run</button>
    </nav>
    {!canManage && <p className="list-detail">Training history is read-only. An administrator must grant the training_operator role to start or change training.</p>}
    {view === "workflow" && <React.Suspense fallback={<p role="status">Loading workflow editor…</p>}><TrainingWorkflow canManage={canManage} canRegister={canRegister} fetchJson={fetchJson} path={path} nodes={nodes} jobs={jobs} models={models} observations={observations} onStarted={(id) => { openRun(id, "run"); refreshAll(); }} /></React.Suspense>}
    <section className="subpanel training-runs" hidden={view !== "history"}><div className="subpanel-header"><div><div className="section-label">History</div><h3>Training runs</h3></div>
      <span className="tag">{historyLoaded ? `${runs.filter((job) => activeStates.has(job.status)).length} active` : "Loading…"}</span></div>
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
        <span className="list-detail" role="status">{historyLoaded ? `${visibleJobs.length} of ${runs.length} runs` : "Loading training runs…"}</span>
      </div>
      {historyLoaded && !runs.length && <p className="list-detail">No training runs. Select New run to build a workflow.</p>}
      {runs.length > 0 && !visibleJobs.length && <p className="list-detail">No runs match these filters.</p>}
      <div className="training-run-list">{visibleJobs.map((job) => <article className={`list-card ${selected === job.id ? "is-selected" : ""}`} key={job.id}>
        <button type="button" className="training-run-open" onClick={() => openRun(job.id, job.kind)}><strong>{job.output_name || job.id}</strong>
          <span className={`tag ${job.status === "failed" ? "is-critical" : ""}`}>{job.status}</span><span className="list-detail">{job.kind === "run" ? `${job.completed_stages} / ${job.total_stages} stages` : `${job.method} · ${job.node_name || "No node"}`}</span></button>
        {<label className="training-compare"><input type="checkbox" checked={compare.includes(job.id)} onChange={(event) => setCompare(event.target.checked ? [...compare, job.id] : compare.filter((id) => id !== job.id))} />Compare</label>}
      </article>)}</div>
      {view === "history" && selectedKind === "run" && selected && !runDetails && <p role="status">Loading selected run…</p>}
      {runDetails && <section ref={runPanel} className="training-selected-run" aria-label="Selected training run" tabIndex={-1}>
      {view === "history" && runDetails?.graph && <React.Suspense fallback={<p role="status">Loading run workflow…</p>}><TrainingWorkflow key={runDetails.id} canManage={canManage} canControl={canControl(runDetails)} canRegister={canRegister} runId={runDetails.id} initialRun={runDetails} onReady={revealRun} fetchJson={fetchJson} path={path} nodes={nodes} jobs={jobs} models={models} observations={observations} /></React.Suspense>}
      {runDetails && !runDetails.graph && <section className="training-cycle" aria-label="Training cycle">
        <div className="card-row"><h4>{runDetails.output_name}</h4><span className="tag">{runDetails.status}</span></div>
        <p className="list-detail">{runDetails.completed_stages} of {runDetails.total_stages} stages completed. Stages have different durations.</p>
        <progress className="model-job-progress-bar" value={runDetails.completed_stages} max={runDetails.total_stages}
          aria-label="Completed stages" aria-valuetext={`${runDetails.completed_stages} of ${runDetails.total_stages} stages completed`} />
        <p className="list-detail">Wall time: {Math.max(0, (new Date(runDetails.finished_at ? `${runDetails.finished_at.replace(" ", "T")}Z` : Date.now()) - new Date(`${runDetails.created_at.replace(" ", "T")}Z`)) / 3600000).toFixed(2)} h</p>
        <p className="list-detail">Started: {new Date(`${runDetails.created_at.replace(" ", "T")}Z`).toLocaleString(undefined, { hourCycle: "h23" })} · {runDetails.phase}</p>
        <div className="training-actions">
          <button className="ghost-button" type="button" disabled={!canControl(runDetails) || controlBusy || (!runDetails.has_active_stages && !["queued", "running", "stopping"].includes(runDetails.status))} onClick={() => actControl(() => control(runDetails, "stop"))}>Stop and save</button>
          <button className="ghost-button" type="button" disabled={!canControl(runDetails) || controlBusy || !["stopped", "failed"].includes(runDetails.status)} onClick={() => actControl(() => control(runDetails, "resume"))}>Resume</button>
          <button className="ghost-button" type="button" disabled={!canControl(runDetails) || controlBusy || runDetails.has_active_stages || activeStates.has(runDetails.status)} onClick={() => actControl(() => control(runDetails, "hide"))}>Hide</button>
        </div>
        {ownerNotice(runDetails)}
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
