import { Link, useNavigate } from "react-router";
import { useOperator } from "../../app/OperatorContext.jsx";
import { formatTimestamp } from "../../app/format.js";
import { pagePath } from "../../app/routes.js";
import { EmptyState } from "../../components/common.jsx";
import {
  acceptsInstructionsVersion,
  formatSkillGroupPath,
  formatSkillVersion,
  reviewStatusClass,
  skillAvailability,
  skillKind,
} from "../../skillsFactory.js";
import { SkillVersionPanel } from "./SkillVersionPanel.jsx";
import { useSkillDetail } from "./useSkillDetail.js";

function skillPath(skillId, version = 0) {
  const base = `${pagePath("skills")}?skill=${encodeURIComponent(skillId)}`;
  return version > 0 ? `${base}&version=${version}` : base;
}

function VersionHistory({ skill, versions, selectedVersion }) {
  const currentVersion = Number(skill?.current_version || 0);
  return (
    <section className="subpanel" aria-labelledby="skill-history-title">
      <div className="subpanel-header">
        <div>
          <div className="section-label">History</div>
          <h3 id="skill-history-title">Versions</h3>
        </div>
        <span className="subpanel-meta">{versions.length} version(s)</span>
      </div>
      <div className="factory-skill-table-shell">
        <table className="factory-skill-table skill-version-table">
          <thead>
            <tr>
              <th>Version</th>
              <th>Kind</th>
              <th>Status</th>
              <th>Created</th>
              <th>Created in</th>
              <th>Reviewed</th>
              <th>Review reason</th>
            </tr>
          </thead>
          <tbody>
            {versions.length === 0 ? (
              <tr>
                <td colSpan="7" className="factory-skill-table-empty">
                  The skill has no versions. Create an instructions version below, or let a model create a program version.
                </td>
              </tr>
            ) : (
              versions.map((version) => (
                <tr key={version.version} className={version.version === selectedVersion ? "is-selected" : ""}>
                  <td>
                    <div className="skill-version-cell">
                      <Link
                        to={skillPath(skill.id, version.version)}
                        aria-current={version.version === selectedVersion ? "true" : undefined}
                      >
                        v{version.version}
                      </Link>
                      {version.version === currentVersion ? <span className="tag is-healthy">current</span> : null}
                    </div>
                  </td>
                  <td>{version.kind}</td>
                  <td><span className={`tag ${reviewStatusClass(version.status)}`}>{version.status}</span></td>
                  <td>{formatTimestamp(version.createdAt)}</td>
                  <td>{version.author.createdIn || "n/a"}</td>
                  <td>{version.reviewedAt ? formatTimestamp(version.reviewedAt) : "not reviewed"}</td>
                  <td>{version.reason || "—"}</td>
                </tr>
              ))
            )}
          </tbody>
        </table>
      </div>
    </section>
  );
}

function MetadataForm({ skill, form, setForm, busy, onSave }) {
  function update(key, value) {
    setForm((current) => ({ ...current, [key]: value }));
  }
  return (
    <section className="subpanel skills-factory-editor-panel" aria-labelledby="skill-metadata-title">
      <div className="subpanel-header">
        <h3 id="skill-metadata-title">Skill record</h3>
      </div>
      <div className="plane-form-grid">
        <label className="field-label">
          <span className="field-label-title">Id</span>
          <input className="text-input" value={skill.id} readOnly />
        </label>
        <label className="field-label">
          <span className="field-label-title">Name</span>
          <input className="text-input" value={form.name} onChange={(event) => update("name", event.target.value)} />
        </label>
        <label className="field-label">
          <span className="field-label-title">Group path</span>
          <input
            className="text-input"
            value={form.groupPath}
            onChange={(event) => update("groupPath", event.target.value)}
            placeholder="code-agent/debugging"
          />
        </label>
      </div>
      <label className="field-label plane-checkbox">
        <input type="checkbox" checked={form.internal} onChange={(event) => update("internal", event.target.checked)} />
        <span>Internal support-layer skill</span>
      </label>
      <div className="toolbar">
        <button className="ghost-button" type="button" disabled={busy} onClick={onSave}>
          Save skill record
        </button>
      </div>
    </section>
  );
}

function InstructionsVersionForm({ form, setForm, busy, canCopy, onCopy, onCreate }) {
  function update(key, value) {
    setForm((current) => ({ ...current, [key]: value }));
  }
  return (
    <section className="subpanel skills-factory-editor-panel" aria-labelledby="skill-new-version-title">
      <div className="subpanel-header">
        <h3 id="skill-new-version-title">New instructions version</h3>
      </div>
      <div className="plane-form-section-meta">
        The plane adds the usage text of an instructions skill to the system prompt. The new version is a draft
        until you approve it. All later versions keep the kind of the first version.
      </div>
      <label className="field-label">
        <span className="field-label-title">Usage (Markdown)</span>
        <textarea
          className="editor-textarea skill-usage-textarea"
          rows={10}
          value={form.usage}
          onChange={(event) => update("usage", event.target.value)}
        />
      </label>
      <label className="field-label">
        <span className="field-label-title">Match terms</span>
        <textarea
          className="editor-textarea plane-form-textarea match-terms-textarea"
          rows={5}
          value={form.matchTermsText}
          onChange={(event) => update("matchTermsText", event.target.value)}
          placeholder={"One term per line\nlogin\nlogout\naccess cookie"}
        />
      </label>
      <div className="plane-form-section-meta">The plane selects the skill for a request by these terms.</div>
      <div className="toolbar">
        <button className="ghost-button" type="button" disabled={busy} onClick={onCreate}>
          Create draft version
        </button>
        {canCopy ? (
          <button className="ghost-button" type="button" disabled={busy} onClick={onCopy}>
            Copy the selected version
          </button>
        ) : null}
      </div>
    </section>
  );
}

// One Skills Factory skill: record, versions, the selected version and new instructions versions.
export function SkillDetailPanel({ tabs, skillId, versionNumber }) {
  const navigate = useNavigate();
  const { deleteFactorySkill, skillsFactory } = useOperator();
  const state = useSkillDetail(skillId, versionNumber, {
    onOpenVersion: (version) => navigate(skillPath(skillId, version)),
  });
  const { detail, detailState } = state;
  const skill = detail.skill;
  const busy = state.busy || skillsFactory.busy;

  async function deleteSkill() {
    if (await deleteFactorySkill(skill)) {
      navigate(pagePath("skills"));
    }
  }

  const backLink = <Link className="ghost-button" to={pagePath("skills")}>Back to catalog</Link>;
  if (!skill) {
    return (
      <section className="panel page-panel models-page-panel">
        <div className="panel-header">
          <div>
            <div className="section-label">Skills Factory</div>
            <h2>Skill {skillId}</h2>
          </div>
          <div className="toolbar">{backLink}</div>
        </div>
        {tabs}
        {detailState.loading ? (
          <div className="summary-meta">Loading the skill…</div>
        ) : (
          <EmptyState title="Skill not loaded" detail={detailState.error || "The skill does not exist."} />
        )}
      </section>
    );
  }

  const availability = skillAvailability(skill);
  return (
    <section className="panel page-panel models-page-panel" aria-labelledby="skill-detail-title">
      <div className="panel-header">
        <div>
          <div className="section-label">Skills Factory skill</div>
          <h2 id="skill-detail-title">{skill.name || skill.id}</h2>
        </div>
        <div className="toolbar">
          {backLink}
          <button className="ghost-button" type="button" disabled={busy} onClick={() => state.reload()}>
            Refresh
          </button>
          <button className="ghost-button danger-button" type="button" disabled={busy} onClick={deleteSkill}>
            Delete skill
          </button>
        </div>
      </div>
      {tabs}
      {state.actionError ? <div className="error-banner" role="alert">{state.actionError}</div> : null}
      {detailState.error ? <div className="error-banner">{detailState.error}</div> : null}
      {skill.blocked_reason ? (
        <div className="warning-banner" role="status">
          Blocked: {skill.blocked_reason}. The current version may not run until its tests pass on an approved parent version.
        </div>
      ) : null}
      <div className="skills-factory-overview-grid">
        <article className="summary-card skills-factory-overview-card">
          <span className="summary-label">Current version</span>
          <strong className="summary-value">{formatSkillVersion(skill.current_version)}</strong>
          <span className="summary-meta">
            {availability.state === "available" ? (
              "Planes run this version"
            ) : (
              <span className={`tag ${availability.className}`}>{availability.label}</span>
            )}
          </span>
        </article>
        <article className="summary-card skills-factory-overview-card">
          <span className="summary-label">Kind</span>
          <strong className="summary-value">{skillKind(detail) || "none"}</strong>
          <span className="summary-meta">
            {formatSkillGroupPath(skill.group_path)}
            {skill.internal ? " · internal" : ""}
          </span>
        </article>
        <article className="summary-card skills-factory-overview-card">
          <span className="summary-label">Planes</span>
          <strong className="summary-value">{detail.planeNames.length}</strong>
          <span className="summary-meta">
            {detail.planeNames.length > 0 ? detail.planeNames.join(", ") : "Not attached to a plane"}
          </span>
        </article>
      </div>
      <div className="skill-detail-stack">
        <VersionHistory skill={skill} versions={detail.versions} selectedVersion={versionNumber} />
        <SkillVersionPanel
          skill={skill}
          version={state.version}
          versionState={state.versionState}
          packageView={state.packageView}
          reviewResult={state.reviewResult}
          busy={busy}
          onApprove={state.approveVersion}
          onRevoke={state.revokeVersion}
          onShowFile={state.showPackageFile}
          closePath={skillPath(skill.id)}
        />
      </div>
      <div className="panel-grid skill-detail-forms">
        <MetadataForm
          skill={skill}
          form={state.metadataForm}
          setForm={state.setMetadataForm}
          busy={busy}
          onSave={state.saveMetadata}
        />
        {acceptsInstructionsVersion(detail) ? (
          <InstructionsVersionForm
            form={state.versionForm}
            setForm={state.setVersionForm}
            busy={busy}
            canCopy={state.version?.kind === "instructions"}
            onCopy={state.copySelectedVersion}
            onCreate={state.createInstructionsVersion}
          />
        ) : (
          <section className="subpanel" aria-labelledby="skill-new-version-title">
            <div className="subpanel-header">
              <h3 id="skill-new-version-title">New versions</h3>
            </div>
            <div className="plane-form-section-meta">Program versions are created by models through the API.</div>
          </section>
        )}
      </div>
    </section>
  );
}
