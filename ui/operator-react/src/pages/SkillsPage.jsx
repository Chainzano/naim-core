import { useEffect, useState } from "react";
import { Link, useNavigate, useSearchParams } from "react-router";
import { fetchJson, skillsFactoryPath } from "../app/api.js";
import { useOperator } from "../app/OperatorContext.jsx";
import { pagePath } from "../app/routes.js";
import { PlaneSkillsPanel } from "../components/PlaneSkillsPanel.jsx";
import { EmptyState } from "../components/common.jsx";
import { buildCreateFactorySkillPayload, buildEmptyFactorySkillForm, buildSkillsFactoryGroupTree, collectSkillsFactoryTreePaths, filterSkillsFactoryItems, formatSkillGroupPath, isBuiltinSkillsFactoryGroupPath, reviewStatusClass, skillAvailability, skillPlaneNames, sortSkillsFactoryItems } from "../skillsFactory.js";
import { SkillDetailPanel } from "./skills/SkillDetailPanel.jsx";

function skillDetailPath(skillId) {
  return `${pagePath("skills")}?skill=${encodeURIComponent(skillId)}`;
}

function selectedGroupForForm(groupPath) {
  return groupPath && !isBuiltinSkillsFactoryGroupPath(groupPath) ? groupPath : "";
}

// Form that creates a skill record. Versions are added on the skill detail.
function CreateSkillForm({ selectedGroupPath }) {
  const navigate = useNavigate();
  const { refreshSkillsFactory } = useOperator();
  const [form, setForm] = useState(() => buildEmptyFactorySkillForm(selectedGroupForForm(selectedGroupPath)));
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState("");

  function update(key, value) {
    setForm((current) => ({ ...current, [key]: value }));
  }

  async function create() {
    const { payload, error: formError } = buildCreateFactorySkillPayload(form);
    if (formError) {
      setError(formError);
      return;
    }
    setBusy(true);
    setError("");
    try {
      const created = await fetchJson(skillsFactoryPath(), { method: "POST", body: JSON.stringify(payload) });
      await refreshSkillsFactory();
      setForm(buildEmptyFactorySkillForm(selectedGroupForForm(selectedGroupPath)));
      navigate(skillDetailPath(created.id || payload.id));
    } catch (requestError) {
      setError(requestError.message || String(requestError));
    } finally {
      setBusy(false);
    }
  }

  return (
    <section className="subpanel skills-factory-editor-panel" aria-labelledby="skill-create-title">
      <div className="subpanel-header">
        <h3 id="skill-create-title">Create skill</h3>
      </div>
      {error ? <div className="error-banner" role="alert">{error}</div> : null}
      <div className="plane-form-grid">
        <label className="field-label">
          <span className="field-label-title">Name</span>
          <input className="text-input" value={form.name} onChange={(event) => update("name", event.target.value)} />
        </label>
        <label className="field-label">
          <span className="field-label-title">Id (optional)</span>
          <input
            className="text-input"
            value={form.id}
            onChange={(event) => update("id", event.target.value)}
            placeholder="csv-report"
            spellCheck="false"
          />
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
      <div className="plane-form-section-meta">
        Without an id the controller makes one from the name. The id does not change later. A new skill has no
        version: add an instructions version on the skill page, or let a model create a program version.
      </div>
      <label className="field-label plane-checkbox">
        <input type="checkbox" checked={form.internal} onChange={(event) => update("internal", event.target.checked)} />
        <span>Internal support-layer skill</span>
      </label>
      <div className="toolbar">
        <button className="ghost-button" type="button" disabled={busy} onClick={create}>
          Create skill
        </button>
      </div>
    </section>
  );
}

function SkillCatalogCard({ item }) {
  const availability = skillAvailability(item);
  const planeNames = skillPlaneNames(item);
  return (
    <article className={`list-card ${item.blocked_reason ? "is-warning" : ""}`}>
      <div className="card-row">
        <div className="skills-factory-item-head">
          <strong>{item.name || item.id}</strong>
          <span className="skills-factory-item-group">{formatSkillGroupPath(item.group_path)}</span>
        </div>
        <div className="toolbar">
          <span className="tag">{planeNames.length} plane(s)</span>
        </div>
      </div>
      <div className="skill-tag-row">
        {item.kind ? <span className="tag">{item.kind}</span> : null}
        <span className={`tag ${availability.className}`}>{availability.label}</span>
        {item.review_status ? (
          <span className={`tag ${reviewStatusClass(item.review_status)}`}>{item.review_status}</span>
        ) : null}
        {item.internal ? <span className="tag is-warning">internal</span> : null}
      </div>
      {item.blocked_reason ? (
        <div className="warning-banner skill-blocked-reason">Blocked: {item.blocked_reason}</div>
      ) : null}
      <div className="list-detail">
        <div className="factory-skill-table-id">{item.id}</div>
        {item.usage_summary ? <div>{item.usage_summary}</div> : null}
        <div>{planeNames.length > 0 ? planeNames.join(", ") : "not attached to any plane"}</div>
      </div>
      <div className="toolbar skills-factory-card-actions">
        <Link className="ghost-button" to={skillDetailPath(item.id)} aria-label={`Open skill ${item.name || item.id}`}>
          Open
        </Link>
      </div>
    </article>
  );
}

function SkillsFactoryPanel({ tabs }) {
  const {
    createFactoryGroup,
    deleteFactoryGroup,
    refreshSkillsFactory,
    renameFactoryGroup,
    setSkillsFactory,
    skillsFactory,
  } = useOperator();
  const groupTree = buildSkillsFactoryGroupTree(skillsFactory.items || [], skillsFactory.groups || []);
  const availableTreePaths = collectSkillsFactoryTreePaths(groupTree);
  const expandedGroupPaths = Array.isArray(skillsFactory.expandedGroupPaths)
    ? skillsFactory.expandedGroupPaths
    : [""];
  const expandedGroupPathSet = new Set(expandedGroupPaths);

  function setExpandedGroupPaths(nextPaths) {
    setSkillsFactory((current) => ({
      ...current,
      expandedGroupPaths: nextPaths,
    }));
  }

  function toggleGroupExpansion(path) {
    const normalizedPath = typeof path === "string" ? path : "";
    setSkillsFactory((current) => {
      const currentPaths = new Set(
        Array.isArray(current.expandedGroupPaths) ? current.expandedGroupPaths : [""],
      );
      if (currentPaths.has(normalizedPath)) {
        currentPaths.delete(normalizedPath);
      } else {
        currentPaths.add(normalizedPath);
      }
      return {
        ...current,
        expandedGroupPaths: [...currentPaths],
      };
    });
  }

  function renderGroupNode(node) {
    const isExpanded = expandedGroupPathSet.has(node.path || "");
    const hasChildren = node.children.length > 0;
    return (
      <div className="skills-factory-group-node" key={node.path || "__root__"}>
        <div className="skills-factory-group-row">
          <button
            className={`ghost-button compact-button skills-factory-group-toggle ${isExpanded ? "is-expanded" : ""}`}
            type="button"
            disabled={!hasChildren}
            onClick={() => toggleGroupExpansion(node.path || "")}
            aria-label={isExpanded ? `Collapse ${node.label}` : `Expand ${node.label}`}
          >
            <span className="skills-factory-group-toggle-glyph">{hasChildren ? "▾" : "•"}</span>
          </button>
          <button
            className={`ghost-button skills-factory-group-button ${skillsFactory.selectedGroupPath === node.path ? "is-active" : ""}`}
            type="button"
            onClick={() =>
              setSkillsFactory((current) => ({ ...current, selectedGroupPath: node.path }))
            }
          >
            <span className="skills-factory-group-copy">
              <span>{node.label}</span>
              {node.direct_skill_count > 0 ? (
                <span className="skills-factory-group-meta">
                  {node.direct_skill_count} direct
                </span>
              ) : null}
            </span>
            <span className="tag">{node.total_skill_count}</span>
          </button>
        </div>
        {hasChildren && isExpanded ? (
          <div className="skills-factory-group-children">
            {node.children.map((child) => renderGroupNode(child))}
          </div>
        ) : null}
      </div>
    );
  }

  const filteredItems = sortSkillsFactoryItems(
    filterSkillsFactoryItems(
      skillsFactory.items || [],
      skillsFactory.search,
      skillsFactory.selectedGroupPath,
    ),
    skillsFactory.sort,
  );
  const allItems = Array.isArray(skillsFactory.items) ? skillsFactory.items : [];
  const selectedBuiltinGroup = isBuiltinSkillsFactoryGroupPath(skillsFactory.selectedGroupPath);
  const attachedPlaneCount = new Set(allItems.flatMap(skillPlaneNames)).size;
  const availabilityCounts = { available: 0, blocked: 0, unavailable: 0 };
  for (const item of allItems) {
    availabilityCounts[skillAvailability(item).state] += 1;
  }
  return (
    <section className="panel page-panel models-page-panel">
      <div className="panel-header">
        <div>
          <div className="section-label">Skills Factory</div>
          <h2>Global skill catalog</h2>
        </div>
        <div className="toolbar">
          <button
            className="ghost-button"
            type="button"
            disabled={skillsFactory.busy}
            onClick={() => refreshSkillsFactory()}
          >
            Refresh factory
          </button>
        </div>
      </div>
      {tabs}
      <div className="page-copy">
        Each skill has versions. Only an approved version runs; a plane uses the current approved version of
        each attached skill.
      </div>
      {skillsFactory.error ? <div className="error-banner">{skillsFactory.error}</div> : null}
      <div className="skills-factory-overview-grid">
        <article className="summary-card skills-factory-overview-card">
          <span className="summary-label">Catalog size</span>
          <strong className="summary-value">{allItems.length}</strong>
          <span className="summary-meta">Skills in the factory</span>
        </article>
        <article className="summary-card skills-factory-overview-card">
          <span className="summary-label">Available</span>
          <strong className="summary-value">{availabilityCounts.available}</strong>
          <span className="summary-meta">
            {availabilityCounts.blocked} blocked, {availabilityCounts.unavailable} without an approved version
          </span>
        </article>
        <article className="summary-card skills-factory-overview-card">
          <span className="summary-label">Planes using skills</span>
          <strong className="summary-value">{attachedPlaneCount}</strong>
          <span className="summary-meta">Unique attached planes across the catalog</span>
        </article>
      </div>
      <div className="panel-grid skills-factory-page-grid">
        <div className="skills-factory-side-stack">
          <section className="subpanel">
            <div className="subpanel-header">
              <div>
                <div className="section-label">Groups</div>
                <h3>Browse tree</h3>
              </div>
            </div>
            <div className="toolbar">
              <button
                className="ghost-button"
                type="button"
                disabled={skillsFactory.busy}
                onClick={createFactoryGroup}
              >
                New group
              </button>
              <button
                className="ghost-button"
                type="button"
                disabled={skillsFactory.busy || !skillsFactory.selectedGroupPath || selectedBuiltinGroup}
                onClick={renameFactoryGroup}
              >
                Rename group
              </button>
              <button
                className="ghost-button danger-button"
                type="button"
                disabled={skillsFactory.busy || !skillsFactory.selectedGroupPath || selectedBuiltinGroup}
                onClick={deleteFactoryGroup}
              >
                Delete group
              </button>
              <button
                className="ghost-button"
                type="button"
                disabled={!skillsFactory.selectedGroupPath}
                onClick={() =>
                  setSkillsFactory((current) => ({ ...current, selectedGroupPath: "" }))
                }
              >
                Show all skills
              </button>
              <button
                className="ghost-button"
                type="button"
                onClick={() => setExpandedGroupPaths(availableTreePaths)}
              >
                Expand all
              </button>
              <button
                className="ghost-button"
                type="button"
                onClick={() => setExpandedGroupPaths([""])}
              >
                Collapse tree
              </button>
            </div>
            <div className="skills-factory-group-tree">
              {renderGroupNode(groupTree)}
            </div>
          </section>
          <CreateSkillForm selectedGroupPath={skillsFactory.selectedGroupPath} />
        </div>
        <section className="subpanel">
          <div className="subpanel-header">
            <div>
              <div className="section-label">Catalog</div>
              <h3>Skills</h3>
            </div>
            <span className="subpanel-meta">{filteredItems.length} item(s)</span>
          </div>
          <div className="skills-factory-catalog-toolbar">
            <label className="field-label">
              <span className="field-label-title">Search</span>
              <input
                className="text-input"
                value={skillsFactory.search}
                onChange={(event) =>
                  setSkillsFactory((current) => ({ ...current, search: event.target.value }))
                }
                placeholder="Filter by id, name, kind, status, usage, or plane"
              />
            </label>
            <label className="field-label">
              <span className="field-label-title">Sort</span>
              <select
                className="text-input"
                value={skillsFactory.sort}
                onChange={(event) =>
                  setSkillsFactory((current) => ({ ...current, sort: event.target.value }))
                }
              >
                <option value="name">Name</option>
                <option value="plane_count">Plane count</option>
              </select>
            </label>
            <div className="skills-factory-active-filter">
              <span className="field-label-title">Scope</span>
              <div className="skills-factory-active-filter-value">
                {skillsFactory.selectedGroupPath
                  ? formatSkillGroupPath(skillsFactory.selectedGroupPath)
                  : "All groups"}
              </div>
            </div>
          </div>
          <div className="list-column model-library-list model-library-list-expanded">
            {filteredItems.length === 0 ? (
              <EmptyState
                title="No skills"
                detail="Create the first skill or change the filter."
              />
            ) : (
              filteredItems.map((item) => <SkillCatalogCard key={item.id} item={item} />)
            )}
          </div>
        </section>
      </div>
    </section>
  );
}

function SkillsTabs({ view }) {
  return (
    <nav className="page-tabs" aria-label="Skills sections">
      <Link className={`tab-link ${view === "factory" ? "active" : ""}`} aria-current={view === "factory" ? "page" : undefined} to={pagePath("skills")}>
        Skills Factory
      </Link>
      <Link className={`tab-link ${view === "plane" ? "active" : ""}`} aria-current={view === "plane" ? "page" : undefined} to={`${pagePath("skills")}?view=plane`}>
        Plane skills
      </Link>
    </nav>
  );
}

// Skills of one plane. The plane is in the `plane` query parameter.
function PlaneSkillsSection({ tabs }) {
  const [searchParams, setSearchParams] = useSearchParams();
  const {
    attachSkill,
    cancelEditSkill,
    detachSkill,
    openSkillsDialog,
    planes,
    refreshSkillsDialog,
    saveSkillForm,
    skillsDialog,
    skillsFactory,
    startEditSkill,
    toggleSkill,
    updateSkillFormField,
  } = useOperator();
  const planeName = searchParams.get("plane") || "";
  useEffect(() => {
    if (planeName) {
      openSkillsDialog(planeName);
    }
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [planeName]);
  return (
    <section className="panel page-panel" aria-labelledby="plane-skills-title">
      <div className="panel-header">
        <div>
          <div className="section-label">Skills</div>
          <h2 id="plane-skills-title">Plane skills</h2>
        </div>
      </div>
      {tabs}
      <div className="page-copy">
        Select a plane to attach Skills Factory skills and to edit their bindings. Enable Skills in the plane editor first.
      </div>
      <label className="field-label plane-skills-select">
        <span>Plane</span>
        <select
          className="text-input"
          value={planeName}
          onChange={(event) => setSearchParams({ view: "plane", plane: event.target.value }, { replace: true })}
        >
          <option value="">Select a plane</option>
          {planes.map((plane) => (
            <option key={plane.name} value={plane.name}>{plane.name}</option>
          ))}
        </select>
      </label>
      {planeName && skillsDialog.planeName === planeName ? (
        <PlaneSkillsPanel
          dialog={skillsDialog}
          factoryItems={skillsFactory.items}
          onRefresh={() => refreshSkillsDialog(planeName)}
          onAttach={attachSkill}
          onEdit={startEditSkill}
          onCancelEdit={cancelEditSkill}
          onFormChange={updateSkillFormField}
          onSave={saveSkillForm}
          onToggle={toggleSkill}
          onDetach={detachSkill}
        />
      ) : (
        <EmptyState title="No plane selected" detail="Select a plane with Skills enabled." />
      )}
    </section>
  );
}

export function SkillsPage() {
  const [searchParams] = useSearchParams();
  const view = searchParams.get("view") === "plane" || searchParams.has("plane") ? "plane" : "factory";
  const skillId = searchParams.get("skill") || "";
  const tabs = <SkillsTabs view={view} />;
  if (view === "plane") {
    return <PlaneSkillsSection tabs={tabs} />;
  }
  if (skillId) {
    return (
      <SkillDetailPanel
        tabs={tabs}
        skillId={skillId}
        versionNumber={Number.parseInt(searchParams.get("version") || "0", 10) || 0}
      />
    );
  }
  return <SkillsFactoryPanel tabs={tabs} />;
}
