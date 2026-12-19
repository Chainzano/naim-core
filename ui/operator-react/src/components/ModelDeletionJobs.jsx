import { modelDeletionSummary, modelLibraryJobStatusClass } from "../app/modelLibraryView.js";

// The deletions of model files, with the files that a failed deletion left.
export function ModelDeletionJobs({ jobs, busy, onHide, onRemove }) {
  return (
    <div className="subpanel model-deletions-panel">
      <div className="subpanel-header">
        <div>
          <div className="section-label">Deletions</div>
          <h3>Model deletions</h3>
        </div>
      </div>
      <div className="list-column">
        {jobs.map((job) => {
          const remaining = job.remaining_paths || [];
          return (
            <article className="list-card" key={job.id}>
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
        })}
      </div>
    </div>
  );
}
