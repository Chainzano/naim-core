const phases = {
  starting: "Preparing checked inputs",
  "preparing-input-manifest": "Reading the input manifest",
  "checking-cached-inputs": "Checking cached files",
  "transferring-inputs": "Receiving input files",
  "linking-inputs": "Preparing shared input files",
  "verifying-inputs": "Checking input files",
  "verifying-feature-cache": "Checking cached features",
  "verifying-source": "Checking a dataset source",
  "verifying-dataset": "Checking the dataset",
  "verifying-input-archive": "Checking the input archive",
  waiting_for_storage: "Waiting for storage space",
  "loading-model": "Loading the model",
};

export function trainingPreparation(job, metrics = [], events = [], now = Date.now()) {
  if (!["queued", "running", "stopping"].includes(job.status)) return null;
  const progress = job.assignment_progress || {};
  const observed = [...events, ...metrics].filter(row => phases[row.phase])
    .sort((a, b) => (a.ts || 0) - (b.ts || 0)).at(-1);
  const phase = observed?.phase || progress.phase || job.phase;
  if (!phases[phase]) return null;
  // A previous input event must not replace fresh executor steps or publication.
  const latest = metrics.at(-1);
  const compute = metrics.findLast(row => ["step", "rows_done", "processed_rows", "cached_recordings"]
    .some(key => Number.isFinite(row[key])));
  const computeEvent = events.findLast(row => ["training", "evaluating", "evaluating-baseline"].includes(row.phase));
  if (progress.phase === "publishing" ||
      (compute && (compute.ts || 0) >= (observed?.ts || 0)) ||
      (computeEvent && (computeEvent.ts || 0) >= (observed?.ts || 0))) return null;
  const measured = { ...progress, ...observed,
    ...(latest?.verification_file && (latest.ts || 0) >= (observed?.ts || 0) ? { file: latest.verification_file,
      verification_file_bytes: latest.verification_file_bytes,
      verification_file_total_bytes: latest.verification_file_total_bytes } : {}),
  };
  const created = job.created_at || "";
  const timestamp = created && Date.parse(/Z$|[+-]\d\d:\d\d$/.test(created) ? created : created.replace(" ", "T") + "Z");
  const elapsed = Number.isFinite(timestamp) ? Math.max(0, (now - timestamp) / 1000) : null;
  return { phase, title: phases[phase], elapsed,
    detail: phase === "starting" ? "The worker prepares and checks the inputs before the executor starts." : measured.detail || measured.message || "",
    file: measured.file,
    filesDone: measured.files_done ?? measured.prepared_files,
    filesTotal: measured.files_total ?? measured.total_files,
    bytesDone: measured.bytes_done ?? measured.verification_file_bytes,
    bytesTotal: measured.bytes_total ?? measured.verification_file_total_bytes,
  };
}
