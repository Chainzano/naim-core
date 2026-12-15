import { describe, expect, it } from "vitest";
import { renderToStaticMarkup } from "react-dom/server";
import { buildNewPlaneFormState, buildPlaneFormStateFromDesiredStateV2 } from "./planeEditor/formState.js";
import { buildDesiredStateV2FromForm } from "./planeEditor/desiredState.js";
import { PlaneFormContext } from "./planeEditor/PlaneFormContext.jsx";
import { SkillsSourcesSection } from "./planeEditor/sections/SkillsSourcesSection.jsx";

function skillsForm(overrides = {}) {
  return {
    ...buildNewPlaneFormState(),
    modelRef: "test/model",
    skillsEnabled: true,
    ...overrides,
  };
}

function renderSection(form) {
  const context = {
    bindCheck: () => () => {},
    factoryGroupTree: { path: "", children: [] },
    factorySkillFilter: "",
    factoryTreePaths: [],
    filteredFactorySkills: [],
    form,
    renderFactoryGroupNode: () => null,
    selectedFactoryGroupPath: "",
    setExpandedFactoryGroupPaths: () => {},
    setFactorySkillFilter: () => {},
    setSelectedFactoryGroupPath: () => {},
    toggleFactorySkill: () => {},
    updateForm: () => {},
  };
  return renderToStaticMarkup(
    <PlaneFormContext.Provider value={context}>
      <SkillsSourcesSection />
    </PlaneFormContext.Provider>,
  );
}

function checkedNames(html) {
  return [...html.matchAll(/<input([^>]*)\/>/g)]
    .filter((match) => / checked=""/.test(match[1]))
    .map((match) => /name="([^"]+)"/.exec(match[1])?.[1])
    .filter(Boolean);
}

describe("plane program skills", () => {
  it("lets the model create skills with read and device by default", () => {
    const form = buildNewPlaneFormState();
    expect(form.programsEnabled).toBe(false);
    expect(form.modelAuthoringEnabled).toBe(true);
    expect(form.modelAuthoringEffects).toEqual(["read", "device"]);
    const state = buildDesiredStateV2FromForm(skillsForm({ programsEnabled: true }));
    expect(state.skills.programs).toEqual({ enabled: true });
    const restored = buildPlaneFormStateFromDesiredStateV2(state);
    expect(restored.programsEnabled).toBe(true);
    expect(restored.modelAuthoringEnabled).toBe(true);
    expect(restored.modelAuthoringEffects).toEqual(["read", "device"]);
  });

  it("writes a changed switch and effect policy and reads them back", () => {
    const state = buildDesiredStateV2FromForm(skillsForm({
      programsEnabled: true,
      modelAuthoringEnabled: false,
      modelAuthoringEffects: ["write", "read", "unknown"],
    }));
    expect(state.skills.programs).toEqual({
      enabled: true,
      model_authoring: { enabled: false, allowed_effects: ["read", "write"] },
    });
    const restored = buildPlaneFormStateFromDesiredStateV2(state);
    expect(restored.modelAuthoringEnabled).toBe(false);
    expect(restored.modelAuthoringEffects).toEqual(["read", "write"]);
    expect(buildDesiredStateV2FromForm(restored).skills.programs).toEqual(state.skills.programs);
  });

  it("keeps the call tokens of a background creation job", () => {
    const restored = buildPlaneFormStateFromDesiredStateV2({
      ...buildDesiredStateV2FromForm(skillsForm({ programsEnabled: true })),
      skills: { enabled: true, programs: { enabled: true, model_authoring: { max_call_tokens: 12000 } } },
    });
    expect(buildDesiredStateV2FromForm(restored).skills.programs).toEqual({
      enabled: true,
      model_authoring: { enabled: true, allowed_effects: ["read", "device"], max_call_tokens: 12000 },
    });
  });

  it("keeps an empty effect policy", () => {
    const state = buildDesiredStateV2FromForm(skillsForm({ programsEnabled: true, modelAuthoringEffects: [] }));
    expect(state.skills.programs.model_authoring).toEqual({ enabled: true, allowed_effects: [] });
    expect(buildPlaneFormStateFromDesiredStateV2(state).modelAuthoringEffects).toEqual([]);
  });

  it("keeps a changed model authoring while program skills are off", () => {
    const state = buildDesiredStateV2FromForm(skillsForm({ programsEnabled: false, modelAuthoringEnabled: false }));
    expect(state.skills.programs).toEqual({
      enabled: false,
      model_authoring: { enabled: false, allowed_effects: ["read", "device"] },
    });
    const restored = buildPlaneFormStateFromDesiredStateV2(state);
    expect(restored.programsEnabled).toBe(false);
    expect(restored.modelAuthoringEnabled).toBe(false);
    // Turning program skills on again keeps the model authoring off.
    expect(buildDesiredStateV2FromForm({ ...restored, programsEnabled: true }).skills.programs)
      .toEqual({ enabled: true, model_authoring: { enabled: false, allowed_effects: ["read", "device"] } });
  });

  it("keeps the runner image of the plane, also while program skills are off", () => {
    const image = "registry.example/naim/skill-runner:abc123";
    const restored = buildPlaneFormStateFromDesiredStateV2({
      ...buildDesiredStateV2FromForm(skillsForm({ programsEnabled: true })),
      skills: { enabled: true, programs: { enabled: true, runner_image: image } },
    });
    expect(restored.programsRunnerImage).toBe(image);
    expect(buildDesiredStateV2FromForm(restored).skills.programs).toEqual({ enabled: true, runner_image: image });
    expect(buildDesiredStateV2FromForm({ ...restored, programsEnabled: false }).skills.programs)
      .toEqual({ enabled: false, runner_image: image });
    expect(buildDesiredStateV2FromForm({ ...restored, modelAuthoringEnabled: false }).skills.programs)
      .toEqual({
        enabled: true,
        runner_image: image,
        model_authoring: { enabled: false, allowed_effects: ["read", "device"] },
      });
  });

  it("writes no programs object without program skills or without Skills", () => {
    expect(buildDesiredStateV2FromForm(skillsForm()).skills.programs).toBeUndefined();
    expect(buildDesiredStateV2FromForm(skillsForm({ skillsEnabled: false, programsEnabled: true })).skills)
      .toBeUndefined();
  });

  it("shows the switch and the effect policy in the Skills section", () => {
    const html = renderSection(skillsForm({ programsEnabled: true }));
    expect(html).toContain("Program skills");
    expect(html).toContain("Model creates skills");
    expect(html).toContain("Effects of model skills");
    expect(checkedNames(html)).toEqual([
      "skills_programs_enabled",
      "skills_model_authoring_enabled",
      "skills_model_authoring_effect_read",
      "skills_model_authoring_effect_device",
    ]);
    expect(html).not.toMatch(/<fieldset class="skill-effects-fieldset" disabled/);
  });

  it("disables the effect policy when the model cannot create skills", () => {
    const off = renderSection(skillsForm({ programsEnabled: true, modelAuthoringEnabled: false }));
    expect(off).toContain("Off: the model uses only approved skills");
    expect(off).toMatch(/<fieldset class="skill-effects-fieldset" disabled/);
    const noPrograms = renderSection(skillsForm());
    expect(noPrograms).toMatch(/name="skills_model_authoring_enabled"[^>]*disabled/);
  });
});
