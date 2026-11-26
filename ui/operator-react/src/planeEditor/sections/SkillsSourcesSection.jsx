import { formatSkillGroupPath, skillAvailability, skillPlaneNames } from "../../skillsFactory.js";
import { AdvancedSection } from "../controls.jsx";
import { usePlaneForm } from "../PlaneFormContext.jsx";

export function SkillsSourcesSection() {
  const {
    factoryGroupTree,
    factorySkillFilter,
    factoryTreePaths,
    filteredFactorySkills,
    form,
    renderFactoryGroupNode,
    selectedFactoryGroupPath,
    setExpandedFactoryGroupPaths,
    setFactorySkillFilter,
    setSelectedFactoryGroupPath,
    toggleFactorySkill,
  } = usePlaneForm();
  return (
    <>
      {form.planeMode === "llm" && form.skillsEnabled ? (
        <AdvancedSection
          title="Skills sources"
          description="Attach Skills Factory skills that this plane needs. The plane uses the current approved version of each skill."
        >
          <label className="field-label">
            <span className="field-label-title">Filter factory skills</span>
            <input
              className="text-input"
              value={factorySkillFilter}
              onChange={(event) => setFactorySkillFilter(event.target.value)}
              placeholder="Search by id, name, kind, status, usage, or plane"
            />
          </label>
          <div className="skills-factory-selector-layout">
            <div className="skills-factory-group-shell">
              <div className="plane-form-section-header">
                <span className="field-label-title">Groups</span>
              </div>
              <div className="toolbar">
                <button
                  className="ghost-button compact-button"
                  type="button"
                  disabled={!selectedFactoryGroupPath}
                  onClick={() => setSelectedFactoryGroupPath("")}
                >
                  Show all
                </button>
                <button
                  className="ghost-button compact-button"
                  type="button"
                  onClick={() => setExpandedFactoryGroupPaths(factoryTreePaths)}
                >
                  Expand all
                </button>
                <button
                  className="ghost-button compact-button"
                  type="button"
                  onClick={() => setExpandedFactoryGroupPaths([""])}
                >
                  Collapse tree
                </button>
              </div>
              <div className="skills-factory-group-tree">
                {renderFactoryGroupNode(factoryGroupTree)}
              </div>
            </div>
            <div className="factory-skill-table-shell">
              <table className="factory-skill-table">
                <thead>
                  <tr>
                    <th>Select</th>
                    <th>Group</th>
                    <th>Name</th>
                    <th>Id</th>
                    <th>Kind</th>
                    <th>Version</th>
                    <th>Planes</th>
                  </tr>
                </thead>
                <tbody>
                  {filteredFactorySkills.length === 0 ? (
                    <tr>
                      <td colSpan="7" className="factory-skill-table-empty">
                        No Skills Factory skills match the current filter.
                      </td>
                    </tr>
                  ) : (
                    filteredFactorySkills.map((item) => {
                      const selected = Array.isArray(form.factorySkillIds)
                        ? form.factorySkillIds.includes(item.id)
                        : false;
                      const availability = skillAvailability(item);
                      return (
                        <tr key={item.id}>
                          <td>
                            <input
                              type="checkbox"
                              aria-label={`Attach ${item.id}`}
                              checked={selected}
                              onChange={() => toggleFactorySkill(item.id)}
                            />
                          </td>
                          <td>{formatSkillGroupPath(item.group_path)}</td>
                          <td>{item.name || "unnamed-skill"}</td>
                          <td className="factory-skill-table-id">{item.id}</td>
                          <td>{item.kind || "none"}</td>
                          <td>
                            <span className={`tag ${availability.className}`} title={item.blocked_reason || undefined}>
                              {availability.label}
                            </span>
                          </td>
                          <td>{skillPlaneNames(item).length}</td>
                        </tr>
                      );
                    })
                  )}
                </tbody>
              </table>
            </div>
          </div>
        </AdvancedSection>
      ) : null}
    </>
  );
}
