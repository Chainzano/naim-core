import { formatTimestamp } from "../app/format.js";
import { buildEmptySkillForm } from "../app/planeView.js";
import { ActionIcon } from "./ActionIcon.jsx";
import { EmptyState, statusDot } from "./common.jsx";

export function SkillsDialog({
  dialog,
  onClose,
  onRefresh,
  onStartCreate,
  onEdit,
  onFormChange,
  onSave,
  onToggle,
  onDelete,
}) {
  if (!dialog?.open) {
    return null;
  }

  const items = Array.isArray(dialog.items) ? dialog.items : [];
  const form = dialog.form || buildEmptySkillForm();
  const editing = dialog.mode === "edit";

  return (
    <div className="modal-backdrop" role="presentation" onClick={onClose}>
      <section
        className="modal-card plane-detail-modal"
        role="dialog"
        aria-modal="true"
        aria-labelledby="skills-dialog-title"
        onClick={(event) => event.stopPropagation()}
      >
        <div className="panel-header">
          <div>
            <div className="section-label">Plane skills</div>
            <h2 id="skills-dialog-title">{dialog.planeName}</h2>
          </div>
          <div className="toolbar">
            <button className="ghost-button" type="button" onClick={onRefresh} disabled={dialog.busy}>
              Refresh
            </button>
            <button className="ghost-button" type="button" onClick={onStartCreate} disabled={dialog.busy}>
              New skill
            </button>
            <button
              className="ghost-button compact-button icon-button"
              type="button"
              aria-label="Close skills dialog"
              title="Close skills dialog"
              onClick={onClose}
            >
              <ActionIcon kind="close" />
            </button>
          </div>
        </div>
        {dialog.error ? <div className="error-banner">{dialog.error}</div> : null}
        <div className="panel-grid">
          <section className="subpanel">
            <div className="subpanel-header">
              <h3>Stored skills</h3>
              <span className="subpanel-meta">{items.length} item(s)</span>
            </div>
            <div className="list-column">
              {items.length === 0 ? (
                <EmptyState
                  title="No skills yet"
                  detail="Create the first skill for this plane and bind it to sessions or explicit request ids later."
                />
              ) : (
                items.map((item) => (
                  <article className="list-card" key={item.id}>
                    <div className="card-row">
                      <div>
                        <strong>{item.name || item.id}</strong>
                        <div className="summary-meta">{item.description || "No description"}</div>
                      </div>
                      <span className={`tag ${item.enabled ? "is-healthy" : "is-warning"}`}>
                        {statusDot(item.enabled ? "is-healthy" : "is-warning")}
                        <span>{item.enabled ? "enabled" : "disabled"}</span>
                      </span>
                    </div>
                    <div className="metric-grid compact-metric-grid">
                      <div className="metric-row"><span>Sessions</span><strong>{Array.isArray(item.session_ids) ? item.session_ids.length : 0}</strong></div>
                      <div className="metric-row"><span>Links</span><strong>{Array.isArray(item.naim_links) ? item.naim_links.length : 0}</strong></div>
                      <div className="metric-row"><span>Updated</span><strong>{formatTimestamp(item.updated_at)}</strong></div>
                    </div>
                    <div className="toolbar">
                      <button className="ghost-button" type="button" onClick={() => onEdit(item)} disabled={dialog.busy}>
                        Edit
                      </button>
                      <button className="ghost-button" type="button" onClick={() => onToggle(item)} disabled={dialog.busy}>
                        {item.enabled ? "Disable" : "Enable"}
                      </button>
                      <button className="ghost-button" type="button" onClick={() => onDelete(item)} disabled={dialog.busy}>
                        Delete
                      </button>
                    </div>
                  </article>
                ))
              )}
            </div>
          </section>

          <section className="subpanel">
            <div className="subpanel-header">
              <h3>{editing ? "Edit skill" : "Create skill"}</h3>
            </div>
            <div className="plane-form-grid">
              <label className="field-label">
                <span className="field-label-title">Name</span>
                <input
                  className="text-input"
                  value={form.name}
                  onChange={(event) => onFormChange("name", event.target.value)}
                />
              </label>
              <label className="field-label plane-checkbox">
                <input
                  type="checkbox"
                  checked={Boolean(form.enabled)}
                  onChange={(event) => onFormChange("enabled", event.target.checked)}
                />
                <span className="field-label-inline">Enabled</span>
              </label>
            </div>
            <label className="field-label">
              <span className="field-label-title">Description</span>
              <textarea
                className="editor-textarea"
                value={form.description}
                onChange={(event) => onFormChange("description", event.target.value)}
                rows={3}
              />
            </label>
            <label className="field-label">
              <span className="field-label-title">Content</span>
              <textarea
                className="editor-textarea"
                value={form.content}
                onChange={(event) => onFormChange("content", event.target.value)}
                rows={10}
              />
            </label>
            <div className="plane-form-grid">
              <label className="field-label">
                <span className="field-label-title">Session ids</span>
                <textarea
                  className="editor-textarea"
                  value={form.sessionIdsText}
                  onChange={(event) => onFormChange("sessionIdsText", event.target.value)}
                  rows={6}
                />
              </label>
              <label className="field-label">
                <span className="field-label-title">Naim links</span>
                <textarea
                  className="editor-textarea"
                  value={form.naimLinksText}
                  onChange={(event) => onFormChange("naimLinksText", event.target.value)}
                  rows={6}
                />
              </label>
            </div>
            <div className="toolbar">
              <button className="ghost-button" type="button" onClick={onSave} disabled={dialog.busy}>
                {editing ? "Save skill" : "Create skill"}
              </button>
            </div>
          </section>
        </div>
      </section>
    </div>
  );
}
