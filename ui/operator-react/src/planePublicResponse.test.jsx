import { describe, expect, it } from "vitest";
import { buildNewPlaneFormState, buildDesiredStateV2FromForm,
  buildPlaneFormStateFromDesiredStateV2, validatePlaneV2Form } from "./planeV2Form.jsx";
describe("plane public response", () => {
  it("keeps existing planes on their current protocol", () => {
    expect(buildNewPlaneFormState().responseProtocol).toBe("default");
  });
  it("round trips the plane-owned protocol and Skill", () => {
    const form = { ...buildNewPlaneFormState(), skillsEnabled: true,
      factorySkillIds: ["response-skill"], responseProtocol: "public-v1", responseSkillId: "response-skill" };
    const state = buildDesiredStateV2FromForm(form);
    expect(state.interaction.response_protocol).toBe("public-v1");
    const restored = buildPlaneFormStateFromDesiredStateV2(state);
    expect(restored.responseSkillId).toBe("response-skill");
    expect(restored.responseProtocol).toBe("public-v1");
  });
  it("rejects a missing or detached response Skill", () => {
    const form = { ...buildNewPlaneFormState(), responseProtocol: "public-v1" };
    expect(validatePlaneV2Form(form).errors).toContain("Public responses require Skills and an attached response Skill.");
  });
});
