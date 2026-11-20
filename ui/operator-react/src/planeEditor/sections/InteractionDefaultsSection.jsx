import { FIELD_INFO } from "../constants.js";
import { AdvancedSection, FieldHint, InfoLabel } from "../controls.jsx";
import { deriveServedModelName } from "../formHelpers.js";
import { usePlaneForm } from "../PlaneFormContext.jsx";
import { RESPONSE_FEATURES, RESPONSE_SKILL_REQUIREMENT } from "../validation.js";

export function InteractionDefaultsSection() {
  const {
    bindCheck,
    bindText,
    form,
    languageOptions,
    resetDerivedField,
    responseRequirements,
    skillsFactoryItems,
  } = usePlaneForm();
  return (
    <>
      {form.planeMode === "llm" ? (
        <AdvancedSection
          title="Interaction defaults"
          description="Override the plane identity exposed to clients and default assistant interaction behavior."
        >
          <div className="plane-form-grid">
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.servedModelName}>Served model name</InfoLabel>
              <input className="text-input" value={form.servedModelName} onChange={bindText("servedModelName")} />
              <FieldHint
                message={!form.servedModelNameManual ? `Derived from plane name: ${deriveServedModelName(form.planeName)}` : ""}
                severity="warning"
              />
            </label>
            <div className="plane-form-section-actions">
              <button
                className="ghost-button compact-button"
                type="button"
                disabled={!form.servedModelNameManual}
                onClick={() => resetDerivedField("servedModelName")}
              >
                Use derived value
              </button>
            </div>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.defaultResponseLanguage}>Default response language</InfoLabel>
              <select
                className="text-input"
                value={form.defaultResponseLanguage}
                onChange={bindText("defaultResponseLanguage")}
              >
                {languageOptions.map((option) => (
                  <option key={option.value} value={option.value}>
                    {option.value}
                  </option>
                ))}
              </select>
            </label>
          </div>
          <div className="plane-form-grid">
            <label className="field-label plane-checkbox">
              <input
                type="checkbox"
                checked={form.followUserLanguage}
                onChange={bindCheck("followUserLanguage")}
              />
              <InfoLabel info={FIELD_INFO.followUserLanguage} className="field-label-inline">
                Follow user language
              </InfoLabel>
            </label>
          </div>
          <div className="plane-form-grid">
            {RESPONSE_FEATURES.map((feature) => {
              const requirements = responseRequirements[feature.key];
              const invalid = Boolean(form[feature.key]) && requirements.length > 0;
              const hintId = `plane-${feature.name}-hint`;
              return (
                <div key={feature.key}>
                  <label className="field-label plane-checkbox">
                    <input
                      type="checkbox"
                      name={feature.name}
                      checked={form[feature.key] ?? feature.defaultValue}
                      onChange={bindCheck(feature.key)}
                      aria-describedby={hintId}
                      aria-invalid={invalid || undefined}
                    />
                    <span className="field-label-inline">{feature.label}</span>
                  </label>
                  <div id={hintId} className={invalid ? "field-hint is-error" : "plane-form-section-copy"}>
                    {FIELD_INFO[feature.key]}
                    {requirements.length > 0 ? ` To use this feature: ${requirements.join(" ")}` : ""}
                  </div>
                </div>
              );
            })}
          </div>
          <AdvancedSection
            title="Response protocol and diagnostics"
            description="Technical settings. Select the protocol explicitly; feature checkboxes do not change it."
          >
            <div className="plane-form-grid">
              <label className="field-label">
                Public response protocol
                <select
                  className="text-input"
                  name="response_protocol"
                  value={form.responseProtocol}
                  onChange={bindText("responseProtocol")}
                >
                  <option value="default">Default</option>
                  <option value="public-v1">Public response protocol (public-v1)</option>
                </select>
              </label>
              {form.responseProtocol === "public-v1" ? (
                <div>
                  <label className="field-label">
                    Response Skill (required)
                    <select
                      className="text-input"
                      name="response_skill_id"
                      value={form.responseSkillId}
                      onChange={bindText("responseSkillId")}
                      required
                      aria-describedby="plane-response-skill-hint"
                      aria-invalid={responseRequirements.actionExplanationsEnabled.includes(RESPONSE_SKILL_REQUIREMENT) || undefined}
                    >
                      <option value="">Select a response Skill</option>
                      {(form.factorySkillIds || []).map((id) => (
                        <option key={id} value={id}>{skillsFactoryItems.find((item) => item.id === id)?.name || id}</option>
                      ))}
                    </select>
                  </label>
                  <div id="plane-response-skill-hint" className="plane-form-section-copy">
                    Enable Skills and select a canonical response Skill attached to this plane in Skills Factory.
                  </div>
                </div>
              ) : null}
              <div>
                <label className="field-label plane-checkbox">
                  <input
                    type="checkbox"
                    name="intermediate_output_enabled"
                    checked={form.intermediateOutputEnabled}
                    onChange={bindCheck("intermediateOutputEnabled")}
                    aria-describedby="plane-intermediate-output-hint"
                  />
                  <span className="field-label-inline">Diagnostic intermediate output</span>
                </label>
                <div id="plane-intermediate-output-hint" className="plane-form-section-copy">
                  {FIELD_INFO.intermediateOutputEnabled}
                </div>
              </div>
            </div>
          </AdvancedSection>
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.systemPrompt}>System prompt</InfoLabel>
            <textarea
              className="editor-textarea plane-form-textarea"
              value={form.systemPrompt}
              onChange={bindText("systemPrompt")}
            />
          </label>
        </AdvancedSection>
      ) : null}
    </>
  );
}
