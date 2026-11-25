import { FIELD_INFO } from "../constants.js";
import { AdvancedSection, FieldHint, InfoLabel } from "../controls.jsx";
import { usePlaneForm } from "../PlaneFormContext.jsx";
import {
  REASONING_BUDGET_MAX,
  REASONING_BUDGET_MIN,
  REASONING_BUDGET_STEP,
  reasoningControlsAvailable,
} from "../validation.js";

function BudgetSlider({ id, title, info, value, min, onChange }) {
  return (
    <label className="field-label reasoning-budget" htmlFor={id}>
      <InfoLabel info={info} htmlFor={id}>
        {title}
      </InfoLabel>
      <div className="reasoning-budget-row">
        <input
          id={id}
          className="reasoning-budget-slider"
          type="range"
          min={min}
          max={REASONING_BUDGET_MAX}
          step={REASONING_BUDGET_STEP}
          value={value}
          onChange={onChange}
        />
        <output className="reasoning-budget-value" htmlFor={id}>
          {value} tokens
        </output>
      </div>
    </label>
  );
}

export function ReasoningSection() {
  const { bindCheck, bindText, form, updateForm } = usePlaneForm();
  if (!reasoningControlsAvailable(form)) return null;
  const instant = Number(form.reasoningInstantBudget);
  const standard = Number(form.reasoningStandardBudget);
  const setBudget = (field) => (event) => {
    const value = Number(event.target.value);
    updateForm((current) => {
      const next = { ...current, [field]: value };
      // The instant budget never exceeds the standard budget.
      if (field === "reasoningInstantBudget" && value > Number(current.reasoningStandardBudget))
        next.reasoningStandardBudget = value;
      if (field === "reasoningStandardBudget" && value < Number(current.reasoningInstantBudget))
        next.reasoningInstantBudget = value;
      return next;
    });
  };
  return (
    <AdvancedSection
      title="Reasoning"
      description="Limits of the model reasoning for the request modes. Clients select instant, standard or high in each request; high has no limit."
      defaultOpen
    >
      <div className="plane-form-grid">
        <label className="field-label plane-checkbox">
          <input
            type="checkbox"
            checked={form.reasoningLimitsEnabled}
            onChange={bindCheck("reasoningLimitsEnabled")}
          />
          <InfoLabel info={FIELD_INFO.reasoningLimitsEnabled} className="field-label-inline">
            Limit reasoning in instant and standard modes
          </InfoLabel>
        </label>
      </div>
      {form.reasoningLimitsEnabled ? (
        <div className="plane-form-grid plane-form-grid-wide">
          <BudgetSlider
            id="plane-reasoning-instant"
            title="Instant"
            info={FIELD_INFO.reasoningInstantBudget}
            value={instant}
            min={REASONING_BUDGET_MIN}
            onChange={setBudget("reasoningInstantBudget")}
          />
          <BudgetSlider
            id="plane-reasoning-standard"
            title="Standard"
            info={FIELD_INFO.reasoningStandardBudget}
            value={standard}
            min={REASONING_BUDGET_MIN}
            onChange={setBudget("reasoningStandardBudget")}
          />
          <div className="field-label">
            <span className="field-label-title">High</span>
            <span className="reasoning-budget-value">No limit</span>
          </div>
        </div>
      ) : null}
      <div className="plane-form-grid">
        <label className="field-label" htmlFor="plane-reasoning-end-text">
          <InfoLabel info={FIELD_INFO.reasoningEndText} htmlFor="plane-reasoning-end-text">
            Closing phrase
          </InfoLabel>
          <input
            id="plane-reasoning-end-text"
            className="text-input"
            maxLength={160}
            placeholder="I must answer now."
            value={form.reasoningEndText}
            onChange={bindText("reasoningEndText")}
          />
          <FieldHint
            message={
              String(form.reasoningEndText || "").trim()
                ? "A change restarts the inference runtime."
                : "Empty: a reached limit ends the reasoning without a closing sentence."
            }
            severity="warning"
          />
        </label>
      </div>
    </AdvancedSection>
  );
}
