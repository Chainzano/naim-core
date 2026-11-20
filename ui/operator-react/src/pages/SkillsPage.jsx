import { useEffect } from "react";
import { Link, useSearchParams } from "react-router";
import { useOperator } from "../app/OperatorContext.jsx";
import { pagePath } from "../app/routes.js";
import { PlaneSkillsPanel } from "../components/PlaneSkillsPanel.jsx";
import { buildEmptySkillForm } from "../app/planeView.js";
import { EmptyState } from "../components/common.jsx";
import { buildSkillsFactoryGroupTree, collectSkillsFactoryTreePaths, filterSkillsFactoryItems, formatSkillGroupPath, isBuiltinSkillsFactoryGroupPath, sortSkillsFactoryItems } from "../skillsFactory.js";

function SkillsFactoryPanel({ tabs }) {
  const {
    createFactoryGroup,
    deleteFactoryGroup,
    deleteFactorySkill,
    refreshSkillsFactory,
    renameFactoryGroup,
    saveFactorySkillForm,
    setSkillsFactory,
    skillsFactory,
    startCreateFactorySkill,
    startEditFactorySkill,
    updateFactorySkillFormField,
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
  const editing = skillsFactory.mode === "edit";
  const form = skillsFactory.form || buildEmptySkillForm();
  const totalItems = Array.isArray(skillsFactory.items) ? skillsFactory.items.length : 0;
  const selectedBuiltinGroup = isBuiltinSkillsFactoryGroupPath(skillsFactory.selectedGroupPath);
  const attachedPlaneCount = new Set(
    (skillsFactory.items || []).flatMap((item) =>
      Array.isArray(item.plane_names) ? item.plane_names : [],
    ),
  ).size;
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
          <button
            className="ghost-button"
            type="button"
            disabled={skillsFactory.busy}
            onClick={startCreateFactorySkill}
          >
            New skill
          </button>
        </div>
      </div>
      {tabs}
      <div className="page-copy">
        Canonical skill content lives here and can be attached to multiple planes.
      </div>
      {skillsFactory.error ? <div className="error-banner">{skillsFactory.error}</div> : null}
      <div className="skills-factory-overview-grid">
        <article className="summary-card skills-factory-overview-card">
          <span className="summary-label">Catalog size</span>
          <strong className="summary-value">{totalItems}</strong>
          <span className="summary-meta">Canonical skills in the factory</span>
        </article>
        <article className="summary-card skills-factory-overview-card">
          <span className="summary-label">Visible now</span>
          <strong className="summary-value">{filteredItems.length}</strong>
          <span className="summary-meta">
            {skillsFactory.selectedGroupPath
              ? formatSkillGroupPath(skillsFactory.selectedGroupPath)
              : "All groups"}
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
          <section className="subpanel skills-factory-editor-panel">
            <div className="subpanel-header">
              <h3>{editing ? "Edit / rename factory skill" : "Create factory skill"}</h3>
            </div>
            <div className="plane-form-grid">
              <label className="field-label">
                <span className="field-label-title">Name</span>
                <input
                  className="text-input"
                  value={form.name}
                  onChange={(event) => updateFactorySkillFormField("name", event.target.value)}
                />
              </label>
              <label className="field-label">
                <span className="field-label-title">Id</span>
                <input className="text-input" value={form.id} readOnly />
              </label>
              <label className="field-label">
                <span className="field-label-title">Group path</span>
                <input
                  className="text-input"
                  value={form.groupPath}
                  onChange={(event) => updateFactorySkillFormField("groupPath", event.target.value)}
                  placeholder="code-agent/debugging"
                />
              </label>
            </div>
            <div className="plane-form-section-meta">
              Use slash-separated groups. Skill ids stay stable; rename and regroup through this
              form.
            </div>
            <label className="field-label plane-checkbox">
              <input
                type="checkbox"
                checked={Boolean(form.internal)}
                onChange={(event) => updateFactorySkillFormField("internal", event.target.checked)}
              />
              <span>
                Mark as internal support-layer skill
              </span>
            </label>
            <label className="field-label">
              <span className="field-label-title">Description</span>
              <textarea
                className="editor-textarea"
                rows={4}
                value={form.description}
                onChange={(event) => updateFactorySkillFormField("description", event.target.value)}
              />
            </label>
            <label className="field-label">
              <span className="field-label-title">Content</span>
              <textarea
                className="editor-textarea"
                rows={12}
                value={form.content}
                onChange={(event) => updateFactorySkillFormField("content", event.target.value)}
              />
            </label>
            <label className="field-label">
              <span className="field-label-title">Match terms</span>
              <textarea
                className="editor-textarea plane-form-textarea match-terms-textarea"
                rows={6}
                value={form.matchTermsText}
                onChange={(event) => updateFactorySkillFormField("matchTermsText", event.target.value)}
                placeholder={"One term per line\nlogin\nlogout\naccess cookie"}
              />
            </label>
            <div className="plane-form-section-meta">
              These terms drive contextual skill matching. One term per line.
            </div>
            <div className="toolbar">
              <button
                className="ghost-button"
                type="button"
                disabled={skillsFactory.busy}
                onClick={saveFactorySkillForm}
              >
                {editing ? "Save skill" : "Create skill"}
              </button>
              <button
                className="ghost-button"
                type="button"
                disabled={skillsFactory.busy}
                onClick={startCreateFactorySkill}
              >
                {editing ? "Cancel edit" : "Reset form"}
              </button>
            </div>
          </section>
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
                placeholder="Filter by id, name, description, content, or plane usage"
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
                title="No factory skills"
                detail="Create the first canonical skill or adjust the current filter."
              />
            ) : (
              filteredItems.map((item) => (
                <article className="list-card" key={item.id}>
                  <div className="card-row">
                    <div className="skills-factory-item-head">
                      <strong>{item.name || item.id}</strong>
                      <span className="skills-factory-item-group">
                        {formatSkillGroupPath(item.group_path)}
                      </span>
                    </div>
                    <div className="toolbar">
                      {item.internal ? <span className="tag is-warning">Internal</span> : null}
                      <span className="tag">{item.plane_count || 0} plane(s)</span>
                    </div>
                  </div>
                  <div className="list-detail">
                    <div className="factory-skill-table-id">{item.id}</div>
                    <div>{item.description || "No description"}</div>
                    <div className="skills-factory-match-terms">
                      <span className="skills-factory-match-terms-label">Match terms</span>
                      <span>
                        {Array.isArray(item.match_terms) && item.match_terms.length > 0
                          ? item.match_terms.join(", ")
                          : "none"}
                      </span>
                    </div>
                    <div>{Array.isArray(item.plane_names) && item.plane_names.length > 0 ? item.plane_names.join(", ") : "not attached to any plane"}</div>
                  </div>
                  <div className="toolbar">
                    <button
                      className="ghost-button"
                      type="button"
                      disabled={skillsFactory.busy}
                      onClick={() => startEditFactorySkill(item)}
                    >
                      Edit
                    </button>
                    <button
                      className="ghost-button danger-button"
                      type="button"
                      disabled={skillsFactory.busy}
                      onClick={() => deleteFactorySkill(item)}
                    >
                      Delete
                    </button>
                  </div>
                </article>
              ))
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
    deleteSkill,
    openSkillsDialog,
    planes,
    refreshSkillsDialog,
    saveSkillForm,
    skillsDialog,
    startCreateSkill,
    startEditSkill,
    toggleSkill,
    updateSkillFormField,
  } = useOperator();
  const planeName = searchParams.get("plane") || "";
  useEffect(() => {
    if (planeName && skillsDialog.planeName !== planeName) {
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
        Select a plane to manage the skills of its skills service. Enable Skills in the plane editor first.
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
          onRefresh={() => refreshSkillsDialog(planeName)}
          onStartCreate={startCreateSkill}
          onEdit={startEditSkill}
          onFormChange={updateSkillFormField}
          onSave={saveSkillForm}
          onToggle={toggleSkill}
          onDelete={deleteSkill}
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
  const tabs = <SkillsTabs view={view} />;
  return view === "plane" ? <PlaneSkillsSection tabs={tabs} /> : <SkillsFactoryPanel tabs={tabs} />;
}
