import { FIELD_INFO } from "../constants.js";
import { AdvancedSection, InfoLabel } from "../controls.jsx";
import { usePlaneForm } from "../PlaneFormContext.jsx";

export function StorageSection() {
  const {
    bindCheck,
    bindNumber,
    bindText,
    form,
  } = usePlaneForm();
  return (
    <>
      <AdvancedSection
        title="Storage and resources"
        description="Control shared-disk size and opt into explicit writable storage only where it is justified."
      >
        <div className="plane-form-grid">
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.sharedDiskGb}>Shared disk GB</InfoLabel>
            <input
              className="text-input"
              type="number"
              min="1"
              value={form.sharedDiskGb}
              onChange={bindNumber("sharedDiskGb")}
            />
          </label>
          <label className="field-label plane-checkbox">
            <input
              type="checkbox"
              checked={form.workerStorageEnabled}
              onChange={bindCheck("workerStorageEnabled")}
            />
            <InfoLabel info={FIELD_INFO.workerStorageEnabled} className="field-label-inline">
              Worker storage
            </InfoLabel>
          </label>
        </div>
        {form.workerStorageEnabled ? (
          <div className="plane-form-grid">
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.workerStorageSizeGb}>Worker storage GB</InfoLabel>
              <input
                className="text-input"
                type="number"
                min="1"
                value={form.workerStorageSizeGb}
                onChange={bindNumber("workerStorageSizeGb")}
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.workerStorageMountPath}>Worker storage mount path</InfoLabel>
              <input
                className="text-input"
                value={form.workerStorageMountPath}
                onChange={bindText("workerStorageMountPath")}
              />
            </label>
          </div>
        ) : null}
      </AdvancedSection>
    </>
  );
}
