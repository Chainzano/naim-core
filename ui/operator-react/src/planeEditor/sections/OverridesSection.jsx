import { FIELD_INFO } from "../constants.js";
import { AdvancedSection, InfoLabel } from "../controls.jsx";
import { usePlaneForm } from "../PlaneFormContext.jsx";

export function OverridesSection() {
  const {
    bindCheck,
    bindNumber,
    bindText,
    form,
  } = usePlaneForm();
  return (
    <>
      <AdvancedSection
        title="Worker overrides"
        description="Override worker container wiring only when the default worker runtime is not enough."
      >
        <div className="plane-form-grid">
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.memoryCapMb}>Worker memory cap MB</InfoLabel>
            <input
              className="text-input"
              type="number"
              min="1"
              value={form.memoryCapMb}
              onChange={bindNumber("memoryCapMb")}
            />
          </label>
          {form.planeMode !== "compute" ? (
            <>
              <label className="field-label">
                <InfoLabel info={FIELD_INFO.workerImage}>Worker image</InfoLabel>
                <input className="text-input" value={form.workerImage} onChange={bindText("workerImage")} />
              </label>
              <label className="field-label">
                <InfoLabel info={FIELD_INFO.workerStartType}>Worker start type</InfoLabel>
                <select
                  className="text-input"
                  value={form.workerStartType}
                  onChange={bindText("workerStartType")}
                >
                  <option value="script">script</option>
                  <option value="command">command</option>
                </select>
              </label>
            </>
          ) : null}
        </div>
        {form.planeMode !== "compute" ? (
          <div className="plane-form-grid">
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.workerStartValue}>
                {form.workerStartType === "script" ? "Worker script ref" : "Worker command"}
              </InfoLabel>
              <input
                className="text-input"
                value={form.workerStartValue}
                onChange={bindText("workerStartValue")}
              />
            </label>
          </div>
        ) : null}
        <label className="field-label">
          <InfoLabel info={FIELD_INFO.workerEnv}>Worker env</InfoLabel>
          <textarea
            className="editor-textarea plane-form-textarea"
            value={form.workerEnvText}
            onChange={bindText("workerEnvText")}
          />
        </label>
      </AdvancedSection>
      {form.planeMode === "llm" ? (
        <AdvancedSection
          title="Infer overrides"
          description="Leave this collapsed unless you need a custom infer container, node pinning, or explicit infer storage."
        >
          <div className="plane-form-toggle">
            <label className="field-label plane-checkbox">
              <input
                type="checkbox"
                checked={form.inferOverridesEnabled}
                onChange={bindCheck("inferOverridesEnabled")}
              />
              <InfoLabel
                info="Enable this only if you want to override the default infer container wiring."
                className="field-label-inline"
              >
                Configure Infer Overrides
              </InfoLabel>
            </label>
            <div className="plane-form-toggle-copy">
              By default infer runs without a private disk. Enable infer storage only when the service truly needs writable local state.
            </div>
          </div>
          {form.inferOverridesEnabled ? (
            <>
              <div className="plane-form-grid">
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.inferImage}>Infer image</InfoLabel>
                  <input className="text-input" value={form.inferImage} onChange={bindText("inferImage")} />
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.inferStartType}>Infer start type</InfoLabel>
                  <select
                    className="text-input"
                    value={form.inferStartType}
                    onChange={bindText("inferStartType")}
                  >
                    <option value="script">script</option>
                    <option value="command">command</option>
                  </select>
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.inferStartValue}>
                    {form.inferStartType === "script" ? "Infer script ref" : "Infer command"}
                  </InfoLabel>
                  <input
                    className="text-input"
                    value={form.inferStartValue}
                    onChange={bindText("inferStartValue")}
                  />
                </label>
              </div>
              <div className="plane-form-grid">
                {form.topologyEnabled ? (
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.inferNode}>Infer node</InfoLabel>
                    <input className="text-input" value={form.inferNode} onChange={bindText("inferNode")} />
                  </label>
                ) : (
                  <div className="field-label">
                    <InfoLabel info={FIELD_INFO.executionNode}>Infer node</InfoLabel>
                    <div className="plane-form-section-copy">
                      Infer colocates with the selected execution node unless legacy topology is enabled.
                    </div>
                  </div>
                )}
                <label className="field-label plane-checkbox">
                  <input
                    type="checkbox"
                    checked={form.inferStorageEnabled}
                    onChange={bindCheck("inferStorageEnabled")}
                  />
                  <InfoLabel info={FIELD_INFO.inferStorageEnabled} className="field-label-inline">
                    Infer storage
                  </InfoLabel>
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.inferStorageSizeGb}>Infer storage GB</InfoLabel>
                  <input
                    className="text-input"
                    type="number"
                    min="1"
                    value={form.inferStorageSizeGb}
                    onChange={bindNumber("inferStorageSizeGb")}
                    disabled={!form.inferStorageEnabled}
                  />
                </label>
              </div>
              <div className="plane-form-grid plane-form-grid-wide">
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.inferStorageMountPath}>Infer storage mount path</InfoLabel>
                  <input
                    className="text-input"
                    value={form.inferStorageMountPath}
                    onChange={bindText("inferStorageMountPath")}
                    disabled={!form.inferStorageEnabled}
                  />
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.inferEnv}>Infer env</InfoLabel>
                  <textarea
                    className="editor-textarea plane-form-textarea"
                    value={form.inferEnvText}
                    onChange={bindText("inferEnvText")}
                  />
                </label>
              </div>
            </>
          ) : null}
        </AdvancedSection>
      ) : null}
    </>
  );
}
