import { useState } from "react";
import { Link } from "react-router";
import { formatTimestamp } from "../app/format.js";
import { buildEmptySkillBindingForm, normalizeAllowedEffects, PROGRAM_BINDING_EFFECTS } from "../app/planeView.js";
import { pagePath } from "../app/routes.js";
import { formatSkillGroupPath, normalizeSkillVersion, skillAvailability } from "../skillsFactory.js";
import { EmptyState, statusDot } from "./common.jsx";

function skillDetailPath(skillId) {
  return `${pagePath("skills")}?skill=${encodeURIComponent(skillId)}`;
}

// Skills of one plane: attach Skills Factory skills, edit the binding, detach.
export function PlaneSkillsPanel({
  dialog,
  factoryItems,
  onRefresh,
  onAttach,
  onEdit,
  onCancelEdit,
  onFormChange,
  onSave,
  onToggle,
  onDetach,
}) {
  const [attachSkillId, setAttachSkillId] = useState("");
  if (!dialog?.open) {
    return null;
  }

  const items = Array.isArray(dialog.items) ? dialog.items : [];
  const attachedIds = new Set(items.map((item) => item.id));
  const attachable = (Array.isArray(factoryItems) ? factoryItems : [])
    .filter((item) => !attachedIds.has(item.id))
    .sort((left, right) => String(left.name || left.id).localeCompare(String(right.name || right.id)));
  const form = dialog.form || buildEmptySkillBindingForm();
  const editing = dialog.mode === "edit" && form.id;
  const editedSkill = editing ? items.find((item) => item.id === form.id) : null;
  const editedProgram = (editedSkill?.kind || editedSkill?.current?.kind) === "program";
  const allowedEffects = normalizeAllowedEffects(form.allowedEffects);

  function toggleEffect(effect, checked) {
    const next = new Set(allowedEffects);
    if (checked) {
      next.add(effect);
    } else {
      next.delete(effect);
    }
    onFormChange("allowedEffects", normalizeAllowedEffects([...next]));
  }

  async function attach() {
    await onAttach(attachSkillId);
    setAttachSkillId("");
  }

  return (
    <section className="plane-skills-panel" aria-labelledby="skills-dialog-title">
      <div className="panel-header">
        <div>
          <div className="section-label">Plane skills</div>
          <h3 id="skills-dialog-title">{dialog.planeName}</h3>
        </div>
        <div className="toolbar">
          <button className="ghost-button" type="button" onClick={onRefresh} disabled={dialog.busy}>
            Refresh
          </button>
        </div>
      </div>
      {dialog.error ? <div className="error-banner">{dialog.error}</div> : null}
      <div className="panel-grid">
        <section className="subpanel">
          <div className="subpanel-header">
            <h3>Attached skills</h3>
            <span className="subpanel-meta">{items.length} item(s)</span>
          </div>
          <div className="list-column">
            {items.length === 0 ? (
              <EmptyState
                title="No skills attached"
                detail="Attach a Skills Factory skill to this plane. Create skills and versions in the Skills Factory."
              />
            ) : (
              items.map((item) => {
                const availability = skillAvailability(item);
                const current = item.current ? normalizeSkillVersion(item.current) : null;
                return (
                  <article className="list-card" key={item.id}>
                    <div className="card-row">
                      <div className="skills-factory-item-head">
                        <strong>{item.name || item.id}</strong>
                        <span className="factory-skill-table-id">{item.id}</span>
                      </div>
                      <span className={`tag ${item.enabled ? "is-healthy" : "is-warning"}`}>
                        {statusDot(item.enabled ? "is-healthy" : "is-warning")}
                        <span>{item.enabled ? "enabled" : "disabled"}</span>
                      </span>
                    </div>
                    <div className="skill-tag-row">
                      {current?.kind ? <span className="tag">{current.kind}</span> : null}
                      <span className={`tag ${availability.className}`}>{availability.label}</span>
                      {item.internal ? <span className="tag is-warning">internal</span> : null}
                      {(item.kind || item.current?.kind) === "program" ? (
                        <span className="tag" title="Program effects that this plane allows">
                          {`Effects: ${normalizeAllowedEffects(item.allowed_effects).join(", ") || "none"}`}
                        </span>
                      ) : null}
                    </div>
                    {item.blocked_reason ? (
                      <div className="warning-banner skill-blocked-reason">Blocked: {item.blocked_reason}</div>
                    ) : null}
                    <div className="metric-grid compact-metric-grid">
                      <div className="metric-row"><span>Sessions</span><strong>{Array.isArray(item.session_ids) ? item.session_ids.length : 0}</strong></div>
                      <div className="metric-row"><span>Links</span><strong>{Array.isArray(item.naim_links) ? item.naim_links.length : 0}</strong></div>
                      <div className="metric-row"><span>Updated</span><strong>{formatTimestamp(item.updated_at)}</strong></div>
                    </div>
                    <div className="toolbar">
                      <Link className="ghost-button" to={skillDetailPath(item.id)}>
                        Open in factory
                      </Link>
                      <button className="ghost-button" type="button" onClick={() => onEdit(item)} disabled={dialog.busy}>
                        Edit binding
                      </button>
                      <button className="ghost-button" type="button" onClick={() => onToggle(item)} disabled={dialog.busy}>
                        {item.enabled ? "Disable" : "Enable"}
                      </button>
                      <button className="ghost-button danger-button" type="button" onClick={() => onDetach(item)} disabled={dialog.busy}>
                        Detach
                      </button>
                    </div>
                  </article>
                );
              })
            )}
          </div>
        </section>

        <div className="skills-factory-side-stack">
          <section className="subpanel">
            <div className="subpanel-header">
              <h3>Attach skill</h3>
            </div>
            <label className="field-label">
              <span className="field-label-title">Skills Factory skill</span>
              <select
                className="text-input"
                value={attachSkillId}
                onChange={(event) => setAttachSkillId(event.target.value)}
                disabled={dialog.busy || attachable.length === 0}
              >
                <option value="">{attachable.length === 0 ? "No more skills to attach" : "Select a skill"}</option>
                {attachable.map((item) => (
                  <option key={item.id} value={item.id}>
                    {`${item.name || item.id} (${formatSkillGroupPath(item.group_path)}, ${skillAvailability(item).label})`}
                  </option>
                ))}
              </select>
            </label>
            <div className="toolbar">
              <button className="ghost-button" type="button" onClick={attach} disabled={dialog.busy || !attachSkillId}>
                Attach
              </button>
            </div>
          </section>

          {editing ? (
            <section className="subpanel">
              <div className="subpanel-header">
                <h3>Binding: {editedSkill?.name || form.id}</h3>
              </div>
              <label className="field-label plane-checkbox">
                <input
                  type="checkbox"
                  checked={Boolean(form.enabled)}
                  onChange={(event) => onFormChange("enabled", event.target.checked)}
                />
                <span className="field-label-inline">Enabled</span>
              </label>
              {editedProgram ? (
                <fieldset className="skill-effects-fieldset">
                  <legend className="field-label-title">Allowed program effects</legend>
                  <p className="skill-effects-hint">
                    A program runs only when the plane allows all of its effects. The client approves its own file, device and app actions.
                  </p>
                  <div className="skill-effects-grid">
                    {PROGRAM_BINDING_EFFECTS.map((effect) => (
                      <label className="node-service-checkbox" key={effect.value}>
                        <input
                          type="checkbox"
                          checked={allowedEffects.includes(effect.value)}
                          onChange={(event) => toggleEffect(effect.value, event.target.checked)}
                          disabled={dialog.busy}
                        />
                        <span>
                          <strong>{effect.label}</strong>
                          <small>{effect.detail}</small>
                        </span>
                      </label>
                    ))}
                  </div>
                  {editedSkill?.current?.effects ? (
                    <p className="skill-effects-hint">
                      {`Current version needs: ${
                        editedSkill.current.effects.filter((effect) => effect !== "none").join(", ") || "no effects"
                      }`}
                    </p>
                  ) : null}
                </fieldset>
              ) : null}
              <div className="plane-form-grid">
                <label className="field-label">
                  <span className="field-label-title">Session ids</span>
                  <textarea
                    className="editor-textarea skill-binding-textarea"
                    value={form.sessionIdsText}
                    onChange={(event) => onFormChange("sessionIdsText", event.target.value)}
                    rows={6}
                    placeholder="One session id per line"
                  />
                </label>
                <label className="field-label">
                  <span className="field-label-title">Naim links</span>
                  <textarea
                    className="editor-textarea skill-binding-textarea"
                    value={form.naimLinksText}
                    onChange={(event) => onFormChange("naimLinksText", event.target.value)}
                    rows={6}
                    placeholder="One link per line"
                  />
                </label>
              </div>
              <div className="toolbar">
                <button className="ghost-button" type="button" onClick={onSave} disabled={dialog.busy}>
                  Save binding
                </button>
                <button className="ghost-button" type="button" onClick={onCancelEdit} disabled={dialog.busy}>
                  Cancel
                </button>
              </div>
            </section>
          ) : null}
        </div>
      </div>
    </section>
  );
}
