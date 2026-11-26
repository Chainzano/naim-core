import { Link } from "react-router";
import { compactBytes, formatTimestamp } from "../../app/format.js";
import { pagePath } from "../../app/routes.js";
import { EmptyState } from "../../components/common.jsx";
import { decodeSkillPackageFile, formatSkillJson, reviewStatusClass, summarizeSkillTests } from "../../skillsFactory.js";

function versionPath(skillId, version) {
  return `${pagePath("skills")}?skill=${encodeURIComponent(skillId)}&version=${version}`;
}

function TagList({ items, empty = "none" }) {
  return items.length > 0 ? (
    <div className="skill-tag-row">
      {items.map((item) => (
        <span className="tag" key={item}>{item}</span>
      ))}
    </div>
  ) : (
    <span className="summary-meta">{empty}</span>
  );
}

function SkillTextBlock({ label, text }) {
  return (
    <div className="skill-text-field">
      <span className="field-label-title">{label}</span>
      <pre className="skill-text-block" tabIndex={0} aria-label={label}>{text}</pre>
    </div>
  );
}

function ReviewResultBanner({ result }) {
  if (result.status === "approved") {
    return <div className="success-banner" role="status">Version {result.version} passed the review and is the current version.</div>;
  }
  if (result.status === "rejected") {
    return (
      <div className="error-banner" role="alert">
        {`Version ${result.version} was rejected${result.reason ? `: ${result.reason}` : ""}.`} See the problems and
        the test report below.
      </div>
    );
  }
  return null;
}

function limitText(value, unit) {
  return value === undefined || value === null ? "default" : `${value}${unit}`;
}

function ProgramFields({ version }) {
  const limits = version.limits;
  const runtime = version.runtime;
  return (
    <>
      <div className="metric-grid compact-metric-grid">
        <div className="metric-row">
          <span>Extends</span>
          <strong>
            {version.extends ? (
              <Link to={versionPath(version.extends.skillId, version.extends.version)}>
                {version.extends.skillId} v{version.extends.version}
              </Link>
            ) : (
              "Skill (base class)"
            )}
          </strong>
        </div>
        <div className="metric-row"><span>Entrypoint</span><strong className="factory-skill-table-id">{version.entrypoint || "n/a"}</strong></div>
        <div className="metric-row"><span>Runtime</span><strong>{runtime.python ? `Python ${runtime.python}` : "n/a"}{runtime.libraries ? `, ${runtime.libraries}` : ""}</strong></div>
        <div className="metric-row"><span>Timeout</span><strong>{limitText(limits.timeout_ms, " ms")}</strong></div>
        <div className="metric-row"><span>Memory</span><strong>{limitText(limits.memory_mb, " MB")}</strong></div>
        <div className="metric-row"><span>Output</span><strong>{limitText(limits.output_kb, " KB")}</strong></div>
        <div className="metric-row"><span>ctx calls</span><strong>{limitText(limits.ctx_calls, "")}</strong></div>
      </div>
      <div className="skill-text-field">
        <span className="field-label-title">Effects</span>
        <TagList items={version.effects} />
      </div>
      <div className="skill-detail-columns">
        <SkillTextBlock label="Input schema" text={formatSkillJson(version.inputSchema)} />
        <SkillTextBlock label="Output schema" text={formatSkillJson(version.outputSchema)} />
      </div>
    </>
  );
}

function PackageFiles({ version, packageView, onShowFile }) {
  const selected = packageView.files.find((file) => file.path === packageView.selectedPath);
  const decoded = selected ? decodeSkillPackageFile(selected.contentBase64) : null;
  return (
    <section className="skill-version-section" aria-labelledby="skill-package-title">
      <div className="subpanel-header">
        <h4 id="skill-package-title">Package files</h4>
        <span className="subpanel-meta factory-skill-table-id">sha256 {version.packageSha256 || "n/a"}</span>
      </div>
      <div className="factory-skill-table-shell">
        <table className="factory-skill-table skill-package-table">
          <thead>
            <tr>
              <th>Path</th>
              <th>Size</th>
              <th>sha256</th>
              <th>File</th>
            </tr>
          </thead>
          <tbody>
            {version.packageFiles.length === 0 ? (
              <tr>
                <td colSpan="4" className="factory-skill-table-empty">The package has no files.</td>
              </tr>
            ) : (
              version.packageFiles.map((file) => (
                <tr key={file.path} className={file.path === packageView.selectedPath ? "is-selected" : ""}>
                  <td className="factory-skill-table-id">{file.path}</td>
                  <td>{compactBytes(Number(file.size || 0))}</td>
                  <td className="factory-skill-table-id skill-hash">{file.sha256}</td>
                  <td>
                    <button
                      className="ghost-button compact-button"
                      type="button"
                      disabled={packageView.loading}
                      onClick={() => onShowFile(file.path)}
                      aria-label={`Show file ${file.path}`}
                    >
                      Show file
                    </button>
                  </td>
                </tr>
              ))
            )}
          </tbody>
        </table>
      </div>
      {packageView.error ? <div className="error-banner">{packageView.error}</div> : null}
      {packageView.loading ? <div className="summary-meta">Loading the package…</div> : null}
      {selected ? (
        decoded.binary ? (
          <div className="warning-banner">{selected.path} is not a UTF-8 text file.</div>
        ) : (
          <SkillTextBlock label={selected.path} text={decoded.text} />
        )
      ) : null}
    </section>
  );
}

function TestReport({ tests }) {
  const summary = summarizeSkillTests(tests);
  return (
    <section className="skill-version-section" aria-labelledby="skill-tests-title">
      <div className="subpanel-header">
        <h4 id="skill-tests-title">Tests</h4>
        {summary ? (
          <span className={`tag ${summary.passed ? "is-healthy" : "is-critical"}`}>
            {summary.passed ? "passed" : "not passed"}
          </span>
        ) : null}
      </div>
      {summary ? (
        <>
          <div className="metric-grid compact-metric-grid">
            <div className="metric-row"><span>Total</span><strong>{summary.total}</strong></div>
            <div className="metric-row"><span>Passed</span><strong>{summary.succeeded}</strong></div>
            <div className="metric-row"><span>Failed</span><strong>{summary.failed}</strong></div>
            <div className="metric-row"><span>Skipped</span><strong>{summary.skipped}</strong></div>
            <div className="metric-row"><span>Run at</span><strong>{formatTimestamp(summary.runAt)}</strong></div>
          </div>
          {summary.error ? <div className="error-banner">Error: {summary.error}</div> : null}
          {summary.violation ? <div className="error-banner">Contract violation: {summary.violation}</div> : null}
          {summary.report ? (
            <details className="skill-test-report">
              <summary>Test report</summary>
              <pre className="skill-text-block" tabIndex={0}>{summary.report}</pre>
            </details>
          ) : null}
        </>
      ) : (
        <div className="summary-meta">The tests did not run yet. They run when the version is approved.</div>
      )}
    </section>
  );
}

function ReviewDetails({ version }) {
  return (
    <section className="skill-version-section" aria-labelledby="skill-review-title">
      <div className="subpanel-header">
        <h4 id="skill-review-title">Review</h4>
        <span className="subpanel-meta">{version.problems.length} problem(s)</span>
      </div>
      <div className="skill-text-field">
        <span className="field-label-title">Passed checks</span>
        <TagList items={version.checks} />
      </div>
      {version.problems.length > 0 ? (
        <div className="factory-skill-table-shell">
          <table className="factory-skill-table skill-problem-table">
            <thead>
              <tr>
                <th>Check</th>
                <th>Location</th>
                <th>Problem</th>
              </tr>
            </thead>
            <tbody>
              {version.problems.map((problem, index) => (
                <tr key={`${problem.check}-${problem.path}-${problem.line}-${index}`}>
                  <td><span className="tag is-critical">{problem.check || "check"}</span></td>
                  <td className="factory-skill-table-id">
                    {problem.path || "package"}
                    {problem.line ? `:${problem.line}` : ""}
                  </td>
                  <td>{problem.message}</td>
                </tr>
              ))}
            </tbody>
          </table>
        </div>
      ) : null}
    </section>
  );
}

// One version of a skill: fields, package, tests, review, and the approve and revoke actions.
export function SkillVersionPanel({
  skill,
  version,
  versionState,
  packageView,
  reviewResult,
  busy,
  onApprove,
  onRevoke,
  onShowFile,
  closePath,
}) {
  if (versionState.loading && !version) {
    return <section className="subpanel"><div className="summary-meta">Loading the version…</div></section>;
  }
  if (versionState.error) {
    return <section className="subpanel"><div className="error-banner">{versionState.error}</div></section>;
  }
  if (!version) {
    return null;
  }
  const isCurrent = Number(skill?.current_version || 0) === version.version;
  const author = version.author;
  const showReviewResult = reviewResult?.version === version.version;
  return (
    <section className="subpanel skill-version-panel" aria-labelledby="skill-version-title">
      <div className="subpanel-header">
        <div>
          <div className="section-label">Version</div>
          <h3 id="skill-version-title">Version {version.version}</h3>
        </div>
        <div className="toolbar">
          {version.status === "draft" ? (
            <button className="ghost-button" type="button" disabled={busy} onClick={() => onApprove(version)}>
              Approve
            </button>
          ) : null}
          {version.status === "approved" ? (
            <button className="ghost-button danger-button" type="button" disabled={busy} onClick={() => onRevoke(version)}>
              Revoke
            </button>
          ) : null}
          <Link className="ghost-button" to={closePath}>Close</Link>
        </div>
      </div>
      <div className="skill-tag-row">
        <span className="tag">{version.kind || "unknown kind"}</span>
        <span className={`tag ${reviewStatusClass(version.status)}`}>{version.status || "unknown"}</span>
        {isCurrent ? <span className="tag is-healthy">current</span> : null}
      </div>
      {showReviewResult ? <ReviewResultBanner result={reviewResult} /> : null}
      {version.reason && version.status !== "approved" && !showReviewResult ? (
        <div className="warning-banner">
          {version.status === "revoked" ? "Revoke reason" : "Review reason"}: {version.reason}
        </div>
      ) : null}
      <div className="metric-grid compact-metric-grid">
        <div className="metric-row"><span>Created</span><strong>{formatTimestamp(version.createdAt)}</strong></div>
        <div className="metric-row"><span>Reviewed</span><strong>{formatTimestamp(version.reviewedAt)}</strong></div>
        <div className="metric-row"><span>Created in</span><strong>{author.createdIn || "n/a"}</strong></div>
        <div className="metric-row"><span>Model</span><strong>{author.model || "n/a"}</strong></div>
        <div className="metric-row"><span>Session</span><strong className="factory-skill-table-id">{author.session || "n/a"}</strong></div>
      </div>
      <SkillTextBlock label="Usage" text={version.usage || "No usage text."} />
      {version.kind === "instructions" ? (
        <div className="skill-text-field">
          <span className="field-label-title">Match terms</span>
          <TagList items={version.matchTerms} />
        </div>
      ) : null}
      {version.kind === "program" ? (
        <>
          <ProgramFields version={version} />
          <PackageFiles version={version} packageView={packageView} onShowFile={onShowFile} />
          <TestReport tests={version.tests} />
        </>
      ) : null}
      <ReviewDetails version={version} />
      {version.kind !== "program" && version.kind !== "instructions" ? (
        <EmptyState title="Unknown kind" detail="This version kind is not known to the operator UI." />
      ) : null}
    </section>
  );
}
