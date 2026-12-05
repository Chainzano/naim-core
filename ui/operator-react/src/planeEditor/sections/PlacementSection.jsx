import { FIELD_INFO, SERVICE_NODE_FIELDS } from "../constants.js";
import { AdvancedSection, FieldHint, InfoLabel, SectionActions, SectionMeta } from "../controls.jsx";
import { usePlaneForm } from "../PlaneFormContext.jsx";

export function PlacementSection() {
  const {
    bindNumber,
    bindShareMode,
    bindText,
    enableSingleHostLayout,
    fieldError,
    form,
    inputClassName,
    nodeOptionsListId,
    placementSummary,
  } = usePlaneForm();
  const workerNodesError = fieldError("Give one worker node for each worker");
  const appNodeError = fieldError("Use the app node or the external app host");
  return (
    <>
      <AdvancedSection
        title="Placement"
        description="The execution node runs infer, app and plane services. Service nodes put a service on another node, for example the services that keep data on the storage node. Worker nodes put each worker on its own node for a plane on several nodes."
      >
        <SectionMeta>{placementSummary}</SectionMeta>
        <SectionActions>
          <button className="ghost-button" type="button" onClick={enableSingleHostLayout}>
            Use selected-node layout
          </button>
        </SectionActions>
        <div className="plane-form-grid">
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.executionNode}>Execution node</InfoLabel>
            <input
              className={inputClassName(Boolean(fieldError("Execution node is required.")))}
              list={nodeOptionsListId}
              value={form.executionNode}
              onChange={bindText("executionNode")}
            />
            <FieldHint message={fieldError("Execution node is required.")} />
          </label>
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.workerNodes}>Worker nodes</InfoLabel>
            <input
              className={inputClassName(Boolean(workerNodesError))}
              placeholder="Empty: workers on the execution node"
              value={form.workerNodes}
              onChange={bindText("workerNodes")}
            />
            <FieldHint message={workerNodesError} />
          </label>
        </div>
        <div className="plane-form-grid">
          {SERVICE_NODE_FIELDS.map(({ field, label, follows }) => (
            <label className="field-label" key={field}>
              <InfoLabel info={FIELD_INFO.serviceNodes}>{label}</InfoLabel>
              <input
                className={inputClassName(field === "appNode" && Boolean(appNodeError))}
                list={nodeOptionsListId}
                placeholder={`Empty: ${follows}`}
                value={form[field]}
                onChange={bindText(field)}
              />
              {field === "appNode" ? <FieldHint message={appNodeError} /> : null}
            </label>
          ))}
        </div>
        <div className="plane-form-grid">
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.placementMode}>Placement mode</InfoLabel>
            <select className="text-input" value={form.placementMode} onChange={bindText("placementMode")}>
              <option value="auto">auto</option>
              <option value="manual">manual</option>
              <option value="movable">movable</option>
            </select>
          </label>
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.shareMode}>Share mode</InfoLabel>
            <select className="text-input" value={form.shareMode} onChange={bindShareMode()}>
              <option value="exclusive">exclusive</option>
              <option value="shared">shared</option>
              <option value="best-effort">best-effort</option>
            </select>
            <FieldHint
              message={
                form.shareMode === "exclusive"
                  ? "Exclusive workers always reserve the whole GPU, so GPU fraction is fixed at 1.0."
                  : fieldError("Exclusive share mode requires GPU fraction equal to 1.0")
              }
              severity={form.shareMode === "exclusive" ? "warning" : "error"}
            />
          </label>
          {form.shareMode !== "exclusive" ? (
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.gpuFraction}>GPU fraction</InfoLabel>
              <input
                className={inputClassName(
                  Boolean(fieldError("Exclusive share mode requires GPU fraction equal to 1.0")),
                )}
                type="number"
                step="0.05"
                min="0"
                max="1"
                value={form.gpuFraction}
                onChange={bindNumber("gpuFraction")}
              />
            </label>
          ) : null}
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.workerGpuDevice}>Worker GPU devices</InfoLabel>
            <input
              className="text-input"
              value={form.workerGpuDevice}
              onChange={bindText("workerGpuDevice")}
            />
          </label>
        </div>
      </AdvancedSection>
    </>
  );
}
