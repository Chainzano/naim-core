import { FIELD_INFO } from "../constants.js";
import { AdvancedSection, FieldHint, InfoLabel, SectionActions, SectionMeta, TopologyNodeRows, WorkerAssignmentRows } from "../controls.jsx";
import { usePlaneForm } from "../PlaneFormContext.jsx";

export function PlacementSection() {
  const {
    assignmentSummary,
    bindCheck,
    bindNumber,
    bindShareMode,
    bindText,
    enableSingleHostLayout,
    fieldError,
    fieldWarning,
    firstMatching,
    form,
    generateSplitHostLayout,
    inputClassName,
    matchAssignmentsToWorkers,
    nodeOptionsListId,
    topologySummary,
    updateTopologyNodes,
    updateWorkerAssignments,
    validation,
  } = usePlaneForm();
  return (
    <>
      <AdvancedSection
        title="Placement and topology"
        description="Execution node selection is the normal path. Custom topology stays available only for legacy split-host and manual placement layouts."
      >
        <SectionMeta>{topologySummary}</SectionMeta>
        <SectionActions>
          <button className="ghost-button" type="button" onClick={enableSingleHostLayout}>
            Use selected-node layout
          </button>
          <button className="ghost-button" type="button" onClick={generateSplitHostLayout}>
            Generate legacy split-host layout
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
          <label className="field-label plane-checkbox">
            <input
              type="checkbox"
              checked={form.topologyEnabled}
              onChange={bindCheck("topologyEnabled")}
            />
            <InfoLabel info={FIELD_INFO.topologyEnabled} className="field-label-inline">
              Custom topology
            </InfoLabel>
          </label>
        </div>
        <label className="field-label">
          <InfoLabel info={FIELD_INFO.topologyNodes}>Topology nodes</InfoLabel>
          <TopologyNodeRows
            nodes={form.topologyNodes}
            disabled={!form.topologyEnabled}
            onChange={updateTopologyNodes}
          />
          <FieldHint
            message={firstMatching(validation.errors, [
              "At least one topology node is required",
              "Each topology node row must have a node name",
              "Topology node names must be unique",
              "Referenced nodes are missing from topology",
            ])}
          />
        </label>
        <SectionMeta>{assignmentSummary}</SectionMeta>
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
        {form.topologyEnabled ? (
          <>
            <div className="plane-form-grid">
              <label className="field-label">
                <InfoLabel info={FIELD_INFO.workerNode}>Worker node</InfoLabel>
                <input className="text-input" value={form.workerNode} onChange={bindText("workerNode")} />
              </label>
              {form.planeMode === "llm" ? (
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.inferNode}>Infer node</InfoLabel>
                  <input className="text-input" value={form.inferNode} onChange={bindText("inferNode")} />
                </label>
              ) : null}
            </div>
            <div className="plane-form-grid">
              <label className="field-label plane-checkbox">
                <input
                  type="checkbox"
                  checked={form.workerAssignmentsEnabled}
                  onChange={bindCheck("workerAssignmentsEnabled")}
                />
                <InfoLabel info={FIELD_INFO.workerAssignmentsEnabled} className="field-label-inline">
                  Per-worker assignments
                </InfoLabel>
              </label>
            </div>
            <SectionActions>
              <button className="ghost-button" type="button" onClick={matchAssignmentsToWorkers}>
                Match assignments to worker count
              </button>
            </SectionActions>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.workerAssignments}>Worker assignments</InfoLabel>
              <WorkerAssignmentRows
                assignments={form.workerAssignments}
                disabled={!form.workerAssignmentsEnabled}
                onChange={updateWorkerAssignments}
              />
              <FieldHint
                message={firstMatching(validation.errors, [
                  "Worker assignments count must match the number of workers",
                  "Each worker assignment must include a node name",
                ])}
              />
              <FieldHint
                message={fieldWarning("Per-worker assignments are easier to reason about")}
                severity="warning"
              />
            </label>
          </>
        ) : (
          <FieldHint
            message="Legacy per-service node pinning and per-worker assignments stay disabled until Custom topology is enabled."
            severity="warning"
          />
        )}
      </AdvancedSection>
    </>
  );
}
