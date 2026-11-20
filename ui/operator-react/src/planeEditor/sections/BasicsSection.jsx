import { FIELD_INFO } from "../constants.js";
import { FieldHint, InfoLabel, SectionHeader } from "../controls.jsx";
import { usePlaneForm } from "../PlaneFormContext.jsx";

export function BasicsSection() {
  const {
    bindPlaneMode,
    bindText,
    fieldError,
    form,
    inputClassName,
  } = usePlaneForm();
  return (
    <>
      <SectionHeader
        title="Plane"
        description="Identity and mode for the plane you are about to create."
      />
      <div className="plane-form-grid">
        <label className="field-label">
          <InfoLabel info={FIELD_INFO.planeName}>Plane name</InfoLabel>
          <input
            className={inputClassName(Boolean(fieldError("Plane name is required")))}
            value={form.planeName}
            onChange={bindText("planeName")}
          />
          <FieldHint message={fieldError("Plane name is required")} />
        </label>
        <label className="field-label">
          <InfoLabel info={FIELD_INFO.planeMode}>Plane mode</InfoLabel>
          <select className="text-input" value={form.planeMode} onChange={bindPlaneMode()}>
            <option value="llm">llm</option>
            <option value="compute">compute</option>
          </select>
        </label>
      </div>
    </>
  );
}
