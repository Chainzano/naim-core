import { FIELD_INFO } from "../constants.js";
import { AdvancedSection, FieldHint, InfoLabel } from "../controls.jsx";
import { deriveServerName } from "../formHelpers.js";
import { usePlaneForm } from "../PlaneFormContext.jsx";

export function NetworkingSection() {
  const {
    bindNumber,
    bindText,
    form,
    resetDerivedField,
  } = usePlaneForm();
  return (
    <>
      <AdvancedSection
        title="Networking"
        description="Override ports and the advertised server name only when defaults are unsuitable."
      >
        <div className="plane-form-grid">
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.gatewayPort}>Gateway port</InfoLabel>
            <input
              className="text-input"
              type="number"
              min="1"
              value={form.gatewayPort}
              onChange={bindNumber("gatewayPort")}
            />
          </label>
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.inferencePort}>Inference port</InfoLabel>
            <input
              className="text-input"
              type="number"
              min="1"
              value={form.inferencePort}
              onChange={bindNumber("inferencePort")}
            />
          </label>
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.serverName}>Server name</InfoLabel>
            <input className="text-input" value={form.serverName} onChange={bindText("serverName")} />
            <FieldHint
              message={!form.serverNameManual ? `Derived from plane name: ${deriveServerName(form.planeName)}` : ""}
              severity="warning"
            />
          </label>
        </div>
        <div className="plane-form-section-actions">
          <button
            className="ghost-button compact-button"
            type="button"
            disabled={!form.serverNameManual}
            onClick={() => resetDerivedField("serverName")}
          >
            Use derived server name
          </button>
        </div>
      </AdvancedSection>
    </>
  );
}
