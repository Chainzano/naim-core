import { describe, expect, it } from "vitest";

import { buildDesiredStateV2FromForm } from "./desiredState.js";
import { buildNewPlaneFormState, buildPlaneFormStateFromDesiredStateV2 } from "./formState.js";
import { newOfficeAgent, newOfficeRole } from "./office.js";
import { validatePlaneV2Form } from "./validation.js";

function officePlane() {
  const form = buildNewPlaneFormState();
  form.planeName = "office-plane";
  form.modelPath = "/models/qwen4.gguf";
  form.runtimeEngine = "llama.cpp";
  return buildDesiredStateV2FromForm(form);
}

describe("plane editor office", () => {
  it("adds no office to a new plane", () => {
    expect(officePlane().office).toBeUndefined();
  });

  it("keeps the office fields that the form does not edit", () => {
    const desiredState = officePlane();
    desiredState.office = {
      enabled: true,
      image: "naim/office:test",
      orchestrator: { prompt: "Plan the goal." },
      limits: { max_agents: 6, max_active_workers: 2, lease_seconds: 120 },
      tools: { device_action: { effect: "external", description: "switch a device" } },
      policies: { external: { allow: [{ tool: "device_action" }] } },
      rooms: [{ name: "Hands", tools: ["device_action"] }],
      roles: [
        { name: "planner", prompt: "You plan.", priority: 5, agents: 1 },
        { name: "classifier", prompt: "You classify.", tools: ["device_action"], priority: 0, agents: 2 },
      ],
    };
    const form = buildPlaneFormStateFromDesiredStateV2(desiredState);
    expect(form.officeEnabled).toBe(true);
    expect(form.officeMaxAgents).toBe("6");
    expect(form.officeRoles.map((role) => role.priority)).toEqual(["5", "0"]);
    expect(form.officeRoles.map((role) => role.agents)).toEqual(["1", "2"]);

    const saved = buildDesiredStateV2FromForm(form);
    expect(saved.office).toEqual(desiredState.office);

    // A stored office that is switched off keeps its settings.
    form.officeEnabled = false;
    expect(buildDesiredStateV2FromForm(form).office).toEqual({ ...desiredState.office, enabled: false });
  });

  it("sets the role priority and the limits from the form", () => {
    const form = buildPlaneFormStateFromDesiredStateV2(officePlane());
    form.officeEnabled = true;
    form.officeMaxAgents = "4";
    form.officeMaxActiveWorkers = "2";
    form.officeRoles = [
      { ...newOfficeRole(), name: "classifier", priority: "0", agents: "2", prompt: "You classify." },
      { ...newOfficeRole(), name: "planner", prompt: "You plan." },
    ];
    expect(validatePlaneV2Form(form).errors.filter((item) => item.startsWith("Office"))).toEqual([]);
    const office = buildDesiredStateV2FromForm(form).office;
    expect(office).toEqual({
      enabled: true,
      limits: { max_agents: 4, max_active_workers: 2 },
      roles: [
        { name: "classifier", prompt: "You classify.", priority: 0, agents: 2 },
        { name: "planner", prompt: "You plan.", priority: 100 },
      ],
    });

    // A plane without a stored office gets none when the switch is off again.
    form.officeEnabled = false;
    expect(buildDesiredStateV2FromForm(form).office).toBeUndefined();
  });

  it("keeps the agents in free text, universal and of a role", () => {
    const desiredState = officePlane();
    desiredState.office = {
      enabled: true,
      limits: { max_agents: 4, max_active_workers: 2 },
      roles: [{ name: "audit", prompt: "You check.", priority: 5, agents: 1 }],
      agents: [{ text: "Mia: cheerful, likes cats." }, { role: "audit", text: "Short and exact." }],
    };
    const form = buildPlaneFormStateFromDesiredStateV2(desiredState);
    expect(form.officeAgents).toEqual([
      { role: "", text: "Mia: cheerful, likes cats." },
      { role: "audit", text: "Short and exact." },
    ]);
    expect(validatePlaneV2Form(form).errors.filter((item) => item.startsWith("Office"))).toEqual([]);
    expect(buildDesiredStateV2FromForm(form).office).toEqual(desiredState.office);

    form.officeAgents = [];
    expect(buildDesiredStateV2FromForm(form).office.agents).toBeUndefined();
  });

  it("refuses wrong agents", () => {
    const form = buildPlaneFormStateFromDesiredStateV2(officePlane());
    form.officeEnabled = true;
    form.officeMaxAgents = "3";
    form.officeMaxActiveWorkers = "1";
    form.officeRoles = [
      { ...newOfficeRole(), name: "audit", agents: "1", prompt: "You check." },
      { ...newOfficeRole(), name: "writer", prompt: "You write." },
      { ...newOfficeRole(), name: "universal", prompt: "Any work." },
    ];
    expect(validatePlaneV2Form(form).errors).toContain("Office role universal: the name is kept for the universal agents.");
    form.officeRoles.pop();
    form.officeAgents = [
      { ...newOfficeAgent(), text: "" },
      { ...newOfficeAgent(), text: "x".repeat(2001) },
      { role: "writer", text: "A writer." },
      { role: "audit", text: "First auditor." },
      { role: "audit", text: "Second auditor." },
      { ...newOfficeAgent(), text: "Third universal." },
    ];
    const errors = validatePlaneV2Form(form).errors.filter((item) => item.startsWith("Office agent"));
    expect(errors).toEqual([
      "Office agent #1: the description is required.",
      "Office agent #2: the description must be at most 2000 characters.",
      "Office agent #3: the role writer must have a fixed number of agents.",
      "Office agents: the role audit has more descriptions than agents.",
      "Office agents: the universal agents and the agents of the roles must not exceed office max agents.",
    ]);
  });

  it("refuses wrong office values", () => {
    const form = buildPlaneFormStateFromDesiredStateV2(officePlane());
    form.officeEnabled = true;
    form.officeMaxAgents = "2";
    form.officeMaxActiveWorkers = "3";
    form.officeRoles = [
      { ...newOfficeRole(), name: "Bad Name", prompt: "x" },
      { ...newOfficeRole(), name: "planner", priority: "101", prompt: "x" },
      { ...newOfficeRole(), name: "planner", priority: "-1", prompt: "" },
      { ...newOfficeRole(), name: "writer", agents: "0", prompt: "x" },
      { ...newOfficeRole(), name: "reviewer", agents: "3", prompt: "x" },
    ];
    const errors = validatePlaneV2Form(form).errors.filter((item) => item.startsWith("Office"));
    expect(errors).toEqual([
      "Office active workers must not exceed office max agents.",
      'Office role Bad Name: the name must use a-z, 0-9, "_" or "-" (at most 48).',
      "Office role planner: the priority must be a whole number from 0 to 100.",
      "Office role planner: the name is used two times.",
      "Office role planner: the priority must be a whole number from 0 to 100.",
      "Office role planner: the prompt is required.",
      "Office role writer: the agents must be empty or a whole number from 1 to 16.",
      "Office roles: the agents of the roles must not exceed office max agents.",
    ]);
  });
});
