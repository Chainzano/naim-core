import { modelDeletionSummary, modelLibraryJobStatusClass } from "../app/modelLibraryView.js";

function ModelDeletionCard({ job, busy, onHide, onRemove }) {
  const remaining = job.remaining_paths || [];
  return (
    <article className="list-card">
      <div className="card-row">
        <strong>{job.model_id || job.path}</strong>
        <span className={`tag ${modelLibraryJobStatusClass(job.status)}`}>{job.status}</span>
      </div>
      <div className="list-detail">
        <div>{job.path}</div>
        <div>{modelDeletionSummary(job)}</div>
        {job.error_message ? <div>{job.error_message}</div> : null}
        {remaining.length > 0 ? (
          <details>
            <summary>Files that were not deleted ({remaining.length})</summary>
            {remaining.map((path) => <div key={path}>{path}</div>)}
          </details>
        ) : null}
      </div>
      <div className="toolbar">
        <button className="ghost-button compact-button" type="button"
          disabled={busy || job.can_hide !== true} onClick={() => onHide(job)}>
          Hide
        </button>
        <button className="ghost-button compact-button" type="button"
          disabled={busy || job.can_delete !== true} onClick={() => onRemove(job)}>
          Remove record
        </button>
      </div>
    </article>
  );
}

// The deletions of model files. The completed ones are folded, so their records
// do not push the catalog down.
export function ModelDeletionJobs({ jobs, ...actions }) {
  const completed = jobs.filter((job) => job.status === "completed");
  const open = jobs.filter((job) => job.status !== "completed");
  const cards = (items) => (
    <div className="list-column">
      {items.map((job) => <ModelDeletionCard key={job.id} job={job} {...actions} />)}
    </div>
  );
  return (
    <div className="subpanel model-deletions-panel">
      <div className="subpanel-header">
        <div>
          <div className="section-label">Deletions</div>
          <h3>Model deletions</h3>
        </div>
      </div>
      {open.length > 0 ? cards(open) : null}
      {completed.length > 0 ? (
        <details className="model-deletions-completed">
          <summary>Completed deletions ({completed.length})</summary>
          {cards(completed)}
        </details>
      ) : null}
    </div>
  );
}
