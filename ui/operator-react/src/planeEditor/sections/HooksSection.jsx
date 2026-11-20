import { FIELD_INFO } from "../constants.js";
import { AdvancedSection, InfoLabel } from "../controls.jsx";
import { usePlaneForm } from "../PlaneFormContext.jsx";

export function HooksSection() {
  const {
    bindText,
    form,
  } = usePlaneForm();
  return (
    <>
      <AdvancedSection
        title="Hooks"
        description="Run an optional post-deploy script after the plane has been materialized."
      >
        <label className="field-label">
          <InfoLabel info={FIELD_INFO.postDeployScript}>Post-deploy script</InfoLabel>
          <input className="text-input" value={form.postDeployScript} onChange={bindText("postDeployScript")} />
        </label>
      </AdvancedSection>
    </>
  );
}
