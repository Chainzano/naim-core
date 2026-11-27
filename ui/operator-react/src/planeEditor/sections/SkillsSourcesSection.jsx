import { PROGRAM_BINDING_EFFECTS } from "../../app/planeView.js";
import { formatSkillGroupPath, skillAvailability, skillPlaneNames } from "../../skillsFactory.js";
import { AdvancedSection } from "../controls.jsx";
import { usePlaneForm } from "../PlaneFormContext.jsx";
import { normalizeModelAuthoringEffects } from "../skillPrograms.js";

// skills.programs: the plane runs program skills; the model may create them.
function ProgramSkillsSettings() {
  const { bindCheck, form, updateForm } = usePlaneForm();
  const authoringActive = Boolean(form.programsEnabled) && form.modelAuthoringEnabled !== false;
  const effects = normalizeModelAuthoringEffects(form.modelAuthoringEffects);
  const toggleEffect = (effect, checked) =>
    updateForm((current) => {
      const next = new Set(normalizeModelAuthoringEffects(current.modelAuthoringEffects));
      if (checked) next.add(effect);
      else next.delete(effect);
      return { ...current, modelAuthoringEffects: normalizeModelAuthoringEffects([...next]) };
    });
  return (
    <AdvancedSection
      title="Program skills"
      description="Program skills run in the skill runner of this plane. The plane uses only approved versions."
      defaultOpen
    >
      <div className="plane-form-grid">
        <div>
          <label className="field-label plane-checkbox">
            <input
              type="checkbox"
              name="skills_programs_enabled"
              checked={Boolean(form.programsEnabled)}
              onChange={bindCheck("programsEnabled")}
              aria-describedby="plane-programs-enabled-hint"
            />
            <span className="field-label-inline">Program skills</span>
          </label>
          <div id="plane-programs-enabled-hint" className="plane-form-section-copy">
            Adds the skill runner service and the tools skill_read and skill_run for the model.
          </div>
        </div>
        <div>
          <label className="field-label plane-checkbox">
            <input
              type="checkbox"
              name="skills_model_authoring_enabled"
              checked={authoringActive}
              disabled={!form.programsEnabled}
              onChange={bindCheck("modelAuthoringEnabled")}
              aria-describedby="plane-model-authoring-hint"
            />
            <span className="field-label-inline">Model creates skills</span>
          </label>
          <div id="plane-model-authoring-hint" className="plane-form-section-copy">
            {authoringActive
              ? "The model can write, check, test and approve new program skills in a response or in a background job. It changes only skills that a model created in this plane."
              : "Off: the model uses only approved skills that are attached to this plane."}
          </div>
        </div>
      </div>
      <fieldset className="skill-effects-fieldset" disabled={!authoringActive}>
        <legend className="field-label-title">Effects of model skills</legend>
        <p className="skill-effects-hint">
          A new model skill gets the effects that it declares and that you select here. A skill with other effects is attached, but it runs only after you allow them in its binding.
        </p>
        <div className="skill-effects-grid">
          {PROGRAM_BINDING_EFFECTS.map((effect) => (
            <label className="node-service-checkbox" key={effect.value}>
              <input
                type="checkbox"
                name={`skills_model_authoring_effect_${effect.value}`}
                checked={effects.includes(effect.value)}
                onChange={(event) => toggleEffect(effect.value, event.target.checked)}
              />
              <span>
                <strong>{effect.label}</strong>
                <small>{effect.detail}</small>
              </span>
            </label>
          ))}
        </div>
      </fieldset>
    </AdvancedSection>
  );
}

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
      {form.planeMode === "llm" && form.skillsEnabled ? <ProgramSkillsSettings /> : null}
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
