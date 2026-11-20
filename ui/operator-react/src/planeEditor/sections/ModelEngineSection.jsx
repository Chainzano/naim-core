import { FIELD_INFO } from "../constants.js";
import { FieldHint, InfoLabel, ModelLibraryPicker, SectionHeader, updatePlaneDialogForm } from "../controls.jsx";
import { usePlaneForm } from "../PlaneFormContext.jsx";

export function ModelEngineSection() {
  const {
    bindNumber,
    bindText,
    fieldError,
    form,
    inputClassName,
    modelLibraryItems,
    selectLocalModel,
    setDialog,
  } = usePlaneForm();
  return (
    <>
      <SectionHeader
        title="Runtime"
        description={
          form.planeMode === "compute"
            ? "Custom worker runtime plane with explicit worker container startup."
            : "Choose the infer runtime and GPU placement layout used by this LLM plane."
        }
      />
      <div className="plane-form-grid">
        {form.planeMode === "llm" ? (
          <>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.runtimeEngine}>Runtime engine</InfoLabel>
              <select
                className="text-input"
                value={form.runtimeEngine}
                onChange={(event) =>
                  updatePlaneDialogForm(setDialog, (current) => ({
                    ...current,
                    runtimeEngine: event.target.value,
                    distributedBackend: event.target.value === "vllm" ? "mp" : "llama_rpc",
                    inferReplicas: event.target.value === "vllm" ? 1 : current.inferReplicas,
                  }))
                }
              >
                <option value="llama.cpp">llama.cpp</option>
                <option value="vllm">vLLM</option>
              </select>
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.distributedBackend}>Backend</InfoLabel>
              <select
                className="text-input"
                value={form.runtimeEngine === "vllm" ? form.distributedBackend : "llama_rpc"}
                onChange={bindText("distributedBackend")}
                disabled={form.runtimeEngine !== "vllm"}
              >
                {form.runtimeEngine === "vllm" ? (
                  <>
                    <option value="mp">mp</option>
                    <option value="ray">ray</option>
                    <option value="local">local</option>
                  </>
                ) : (
                  <option value="llama_rpc">llama_rpc</option>
                )}
              </select>
            </label>
          </>
        ) : null}
        <label className="field-label">
          <InfoLabel info={FIELD_INFO.workers}>Workers</InfoLabel>
          <input
            className="text-input"
            type="number"
            min="1"
            value={form.workers}
            onChange={bindNumber("workers")}
          />
        </label>
        {form.planeMode === "compute" ? (
          <>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.workerImage}>Worker image</InfoLabel>
              <input
                className={inputClassName(Boolean(fieldError("Worker image is required for compute planes.")))}
                value={form.workerImage}
                onChange={bindText("workerImage")}
              />
              <FieldHint message={fieldError("Worker image is required for compute planes.")} />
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
      {form.planeMode === "compute" ? (
        <div className="plane-form-grid">
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.workerStartValue}>
              {form.workerStartType === "script" ? "Worker script ref" : "Worker command"}
            </InfoLabel>
            <input
              className={inputClassName(Boolean(fieldError("Worker start is required for compute planes.")))}
              value={form.workerStartValue}
              onChange={bindText("workerStartValue")}
            />
            <FieldHint message={fieldError("Worker start is required for compute planes.")} />
          </label>
        </div>
      ) : null}
      {form.planeMode === "llm" ? (
        <>
          <SectionHeader
            title="Model"
            description="Choose a local model or point the plane at a remote model source."
          />
          <div className="plane-form-grid">
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.modelSourceType}>Model source type</InfoLabel>
              <select
                className="text-input"
                value={form.modelSourceType}
                onChange={bindText("modelSourceType")}
              >
                <option value="library">library</option>
                <option value="local">local</option>
                <option value="huggingface">huggingface</option>
                <option value="catalog">catalog</option>
                <option value="url">url</option>
              </select>
            </label>
          </div>

          <div className="plane-form-grid">
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.modelRef}>Model ref</InfoLabel>
              <input
                className={inputClassName(
                  Boolean(fieldError("Model ref is required for catalog or huggingface sources")),
                )}
                value={form.modelRef}
                onChange={bindText("modelRef")}
              />
              <FieldHint
                message={fieldError("Model ref is required for catalog or huggingface sources")}
              />
            </label>
          </div>

          {form.modelSourceType === "library" || form.modelSourceType === "local" ? (
            <div className="field-label">
              <InfoLabel
                info="Choose one locally available model from Model Library. The selected row becomes the plane model source."
                className="field-label-title"
              >
                Model Library
              </InfoLabel>
              <ModelLibraryPicker
                items={modelLibraryItems}
                selectedPath={form.modelPath}
                onSelect={selectLocalModel}
              />
              <FieldHint
                message={
                  fieldError("Local model path is required when model source type is local") ||
                  fieldError("Model Library selection is required when model source type is library")
                }
              />
            </div>
          ) : null}

          {form.modelSourceType === "url" ? (
            <div className="plane-form-grid plane-form-grid-wide">
              <label className="field-label">
                <InfoLabel info={FIELD_INFO.modelUrl}>Primary model URL</InfoLabel>
                <input
                  className={inputClassName(
                    Boolean(fieldError("At least one model URL is required for url sources")),
                  )}
                  value={form.modelUrl}
                  onChange={bindText("modelUrl")}
                />
                <FieldHint
                  message={fieldError("At least one model URL is required for url sources")}
                />
              </label>
              <label className="field-label">
                <InfoLabel info={FIELD_INFO.modelUrls}>Additional model URLs</InfoLabel>
                <textarea
                  className="editor-textarea plane-form-textarea"
                  value={form.modelUrls}
                  onChange={bindText("modelUrls")}
                />
              </label>
            </div>
          ) : null}
        </>
      ) : null}
    </>
  );
}
