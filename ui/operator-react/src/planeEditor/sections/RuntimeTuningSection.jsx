import { MODEL_LIBRARY_QUANTIZATION_FILTERS } from "../../modelLibrary.js";
import { FIELD_INFO, VLLM_KV_CACHE_DTYPES } from "../constants.js";
import { AdvancedSection, FieldHint, InfoLabel, updatePlaneDialogForm } from "../controls.jsx";
import { deriveVllmTunedConfigFolder } from "../formHelpers.js";
import { usePlaneForm } from "../PlaneFormContext.jsx";
import { mtpControlsAvailable } from "../validation.js";

export function RuntimeTuningSection() {
  const {
    bindCheck,
    bindNumber,
    bindText,
    fieldError,
    fieldWarning,
    form,
    inputClassName,
    nodeOptionsListId,
    prefixMatchUnitError,
    setDialog,
  } = usePlaneForm();
  return (
    <>
      <AdvancedSection
        title="Runtime tuning"
        description="Override performance and model materialization settings when the defaults are not enough."
      >
        {form.planeMode === "llm" ? (
          <>
            <div className="plane-form-grid">
              {form.runtimeEngine === "llama.cpp" ? (
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.inferReplicas}>Infer replicas</InfoLabel>
                  <input
                    className={inputClassName(
                      Boolean(
                        fieldError("Infer replicas must be a positive integer") ||
                          fieldError("Workers must be divisible by infer replicas"),
                      ),
                    )}
                    type="number"
                    min="1"
                    value={form.inferReplicas}
                    onChange={bindNumber("inferReplicas")}
                  />
                  <FieldHint message={fieldError("Infer replicas must be a positive integer")} />
                  <FieldHint message={fieldError("Workers must be divisible by infer replicas")} />
                </label>
              ) : null}
              <label className="field-label">
                <InfoLabel info={FIELD_INFO.maxModelLen}>Max model len</InfoLabel>
                <input
                  className="text-input"
                  type="number"
                  min="1"
                  value={form.maxModelLen}
                  onChange={bindNumber("maxModelLen")}
                />
              </label>
              <label className="field-label">
                <InfoLabel info={FIELD_INFO.maxNumSeqs}>Max num seqs</InfoLabel>
                <input
                  className="text-input"
                  type="number"
                  min="1"
                  value={form.maxNumSeqs}
                  onChange={bindNumber("maxNumSeqs")}
                />
              </label>
              {form.runtimeEngine === "vllm" ? (
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.maxNumBatchedTokens}>
                    Max batched tokens
                  </InfoLabel>
                  <input
                    className="text-input"
                    type="number"
                    min="0"
                    value={form.maxNumBatchedTokens}
                    onChange={bindNumber("maxNumBatchedTokens")}
                  />
                </label>
              ) : null}
            </div>
            {mtpControlsAvailable(form) ? (
              <div className="plane-form-grid">
                <label className="field-label plane-checkbox">
                  <input
                    type="checkbox"
                    checked={form.mtpEnabled}
                    onChange={bindCheck("mtpEnabled")}
                  />
                  <InfoLabel info={FIELD_INFO.mtpEnabled} className="field-label-inline">
                    MTP speculative decoding
                  </InfoLabel>
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.mtpTokens}>MTP draft tokens</InfoLabel>
                  <input
                    className={inputClassName(Boolean(fieldError("MTP draft token count must be at least 1")))}
                    type="number"
                    min="1"
                    step="1"
                    value={form.mtpTokens}
                    onChange={bindText("mtpTokens")}
                    disabled={!form.mtpEnabled}
                  />
                  <FieldHint message={fieldError("MTP draft token count must be at least 1")} />
                </label>
              </div>
            ) : null}
            {form.runtimeEngine === "vllm" ? (
              <div className="plane-form-grid">
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.tensorParallelSize}>Tensor parallel size</InfoLabel>
                  <input
                    className={inputClassName(Boolean(fieldError("Tensor parallel size must be a positive integer")))}
                    type="number"
                    min="1"
                    value={form.tensorParallelSize}
                    onChange={bindNumber("tensorParallelSize")}
                  />
                  <FieldHint message={fieldError("Tensor parallel size must be a positive integer")} />
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.pipelineParallelSize}>Pipeline parallel size</InfoLabel>
                  <input
                    className={inputClassName(Boolean(fieldError("Pipeline parallel size must be a positive integer")))}
                    type="number"
                    min="1"
                    value={form.pipelineParallelSize}
                    onChange={bindNumber("pipelineParallelSize")}
                  />
                  <FieldHint message={fieldError("Pipeline parallel size must be a positive integer")} />
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.vllmDtype}>vLLM dtype</InfoLabel>
                  <select className="text-input" value={form.vllmDtype} onChange={bindText("vllmDtype")}>
                    <option value="auto">auto</option>
                    <option value="float16">float16</option>
                    <option value="bfloat16">bfloat16</option>
                    <option value="float32">float32</option>
                  </select>
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.vllmKvCacheDtype}>vLLM KV cache dtype</InfoLabel>
                  <select
                    className="text-input"
                    value={form.vllmKvCacheDtype}
                    onChange={bindText("vllmKvCacheDtype")}
                  >
                    {VLLM_KV_CACHE_DTYPES.map((value) => (
                      <option key={value} value={value}>{value}</option>
                    ))}
                  </select>
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.vllmQuantization}>vLLM quantization</InfoLabel>
                  <input
                    className="text-input"
                    value={form.vllmQuantization}
                    onChange={bindText("vllmQuantization")}
                    placeholder="awq, gptq, bitsandbytes, ..."
                  />
                </label>
                <label className="field-label plane-checkbox">
                  <input
                    type="checkbox"
                    checked={form.vllmTrustRemoteCode}
                    onChange={bindCheck("vllmTrustRemoteCode")}
                  />
                  <InfoLabel info={FIELD_INFO.vllmTrustRemoteCode} className="field-label-inline">
                    Trust remote code
                  </InfoLabel>
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.vllmTokenizerMode}>Tokenizer mode</InfoLabel>
                  <input
                    className="text-input"
                    value={form.vllmTokenizerMode}
                    onChange={bindText("vllmTokenizerMode")}
                    placeholder="auto, hf, mistral, inkling, ..."
                  />
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.vllmReasoningParser}>Reasoning parser</InfoLabel>
                  <input
                    className="text-input"
                    value={form.vllmReasoningParser}
                    onChange={bindText("vllmReasoningParser")}
                    placeholder="deepseek_r1, ..."
                  />
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.vllmToolCallParser}>Tool-call parser</InfoLabel>
                  <input
                    className={inputClassName(Boolean(fieldError("vLLM auto tool choice requires a tool-call parser")))}
                    value={form.vllmToolCallParser}
                    onChange={bindText("vllmToolCallParser")}
                    placeholder="qwen3_coder, hermes, ..."
                  />
                  <FieldHint message={fieldError("vLLM auto tool choice requires a tool-call parser")} />
                </label>
                <label className="field-label plane-checkbox">
                  <input
                    type="checkbox"
                    checked={form.vllmEnableAutoToolChoice}
                    onChange={bindCheck("vllmEnableAutoToolChoice")}
                  />
                  <InfoLabel info={FIELD_INFO.vllmEnableAutoToolChoice} className="field-label-inline">
                    Auto tool choice
                  </InfoLabel>
                </label>
                <label className="field-label plane-checkbox">
                  <input
                    type="checkbox"
                    checked={form.vllmLanguageModelOnly}
                    onChange={bindCheck("vllmLanguageModelOnly")}
                  />
                  <InfoLabel info={FIELD_INFO.vllmLanguageModelOnly} className="field-label-inline">
                    Language-model-only
                  </InfoLabel>
                </label>
                <label className="field-label plane-checkbox">
                  <input
                    type="checkbox"
                    checked={form.vllmPrefixCachingEnabled}
                    onChange={bindCheck("vllmPrefixCachingEnabled")}
                  />
                  <InfoLabel info={FIELD_INFO.vllmPrefixCachingEnabled} className="field-label-inline">
                    Prefix caching
                  </InfoLabel>
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.vllmPrefixMatchUnit}>Prefix match unit</InfoLabel>
                  <input
                    className={inputClassName(Boolean(prefixMatchUnitError))}
                    type="number"
                    min="0"
                    max="65536"
                    step="1"
                    value={form.vllmPrefixMatchUnit}
                    onChange={bindNumber("vllmPrefixMatchUnit")}
                    disabled={!form.vllmPrefixCachingEnabled}
                    aria-invalid={Boolean(prefixMatchUnitError)}
                    aria-describedby={
                      prefixMatchUnitError ? "vllm-prefix-match-unit-error" : undefined
                    }
                  />
                  <FieldHint
                    id="vllm-prefix-match-unit-error"
                    message={prefixMatchUnitError}
                  />
                </label>
                <label className="field-label plane-checkbox">
                  <input
                    type="checkbox"
                    checked={form.vllmTunedConfigEnabled}
                    onChange={bindCheck("vllmTunedConfigEnabled")}
                  />
                  <InfoLabel info={FIELD_INFO.vllmTunedConfigEnabled} className="field-label-inline">
                    MoE tuned config
                  </InfoLabel>
                </label>
                <label className="field-label plane-form-wide">
                  <InfoLabel info={FIELD_INFO.vllmTunedConfigFolder}>MoE tuned config folder</InfoLabel>
                  <div className="inline-field-actions">
                    <input
                      className={inputClassName(Boolean(fieldError("vLLM MoE tuned config folder is required")))}
                      value={form.vllmTunedConfigFolder}
                      onChange={bindText("vllmTunedConfigFolder")}
                      disabled={!form.vllmTunedConfigEnabled}
                      placeholder={deriveVllmTunedConfigFolder(form.planeName)}
                    />
                    <button
                      type="button"
                      className="ghost-button compact-button"
                      disabled={!form.vllmTunedConfigEnabled}
                      onClick={() =>
                        updatePlaneDialogForm(setDialog, (current) => ({
                          ...current,
                          vllmTunedConfigFolder: deriveVllmTunedConfigFolder(current.planeName),
                        }))
                      }
                    >
                      Use plane path
                    </button>
                  </div>
                  <div className="field-hint">
                    Create or refresh this folder with naim-inferctl tune-vllm-moe-config on the target vLLM node.
                  </div>
                  <FieldHint message={fieldError("vLLM MoE tuned config folder is required")} />
                  <FieldHint message={fieldWarning("vLLM FP8 MoE planes should use a tuned config folder")} severity="warning" />
                </label>
              </div>
            ) : null}
            <div className="plane-form-grid">
              <label className="field-label">
                <InfoLabel info={FIELD_INFO.gpuMemoryUtilization}>GPU memory utilization</InfoLabel>
                <input
                  className="text-input"
                  type="number"
                  step="0.05"
                  min="0.05"
                  max="1"
                  value={form.gpuMemoryUtilization}
                  onChange={bindNumber("gpuMemoryUtilization")}
                />
              </label>
              {form.runtimeEngine === "vllm" ? (
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.vllmKvCacheMemoryBytes}>KV cache memory bytes</InfoLabel>
                  <input
                    className="text-input"
                    type="number"
                    min="0"
                    step="1073741824"
                    value={form.vllmKvCacheMemoryBytes}
                    onChange={bindNumber("vllmKvCacheMemoryBytes")}
                  />
                </label>
              ) : null}
            </div>
            {form.modelSourceType !== "local" ? (
              <>
                <div className="plane-form-grid">
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.materializationMode}>Materialization mode</InfoLabel>
                  <select
                    className="text-input"
                    value={form.materializationMode}
                    onChange={bindText("materializationMode")}
                  >
                    <option value="prepare_on_worker">prepare_on_worker</option>
                    <option value="download">download</option>
                    <option value="reference">reference</option>
                    <option value="copy">copy</option>
                  </select>
                </label>
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.materializationLocalPath}>Materialization local path</InfoLabel>
                    <input
                      className="text-input"
                      value={form.materializationLocalPath}
                      onChange={bindText("materializationLocalPath")}
                    />
                  </label>
                </div>
                {form.materializationMode === "prepare_on_worker" ? (
                  <>
                    <div className="plane-form-grid">
                      <label className="field-label">
                        <InfoLabel info={FIELD_INFO.sourceStorageNode}>Source storage node</InfoLabel>
                        <input
                          className={inputClassName(
                            Boolean(fieldError("Source storage node is required for worker model preparation")),
                          )}
                          list={nodeOptionsListId}
                          value={form.materializationSourceNodeName}
                          onChange={bindText("materializationSourceNodeName")}
                        />
                        <FieldHint message={fieldError("Source storage node is required for worker model preparation")} />
                      </label>
                      <label className="field-label">
                        <InfoLabel info={FIELD_INFO.modelQuantization}>Quantization</InfoLabel>
                        <select
                          className="text-input"
                          value={form.modelQuantization}
                          onChange={bindText("modelQuantization")}
                        >
                          {MODEL_LIBRARY_QUANTIZATION_FILTERS.map((quantization) => (
                            <option key={quantization} value={quantization}>
                              {quantization}
                            </option>
                          ))}
                        </select>
                      </label>
                    </div>
                    <div className="plane-form-grid">
                      <label className="field-label">
                        <span className="field-label-title">Source format</span>
                        <input
                          className="text-input"
                          value={form.materializationSourceFormat}
                          onChange={bindText("materializationSourceFormat")}
                          placeholder="gguf, model-directory, safetensors"
                        />
                      </label>
                      <label className="field-label">
                        <span className="field-label-title">Source quantization</span>
                        <input
                          className="text-input"
                          value={form.materializationSourceQuantization}
                          onChange={bindText("materializationSourceQuantization")}
                          placeholder="Q8_0, Q4_K_M, base"
                        />
                      </label>
                      <label className="field-label">
                        <span className="field-label-title">Output format</span>
                        <input
                          className="text-input"
                          value={form.materializationDesiredOutputFormat}
                          onChange={bindText("materializationDesiredOutputFormat")}
                        />
                      </label>
                    </div>
                    <label className="field-label">
                      <span className="field-label-title">Source paths</span>
                      <textarea
                        className="editor-textarea plane-form-textarea"
                        value={(form.materializationSourcePaths || []).join("\n")}
                        onChange={(event) =>
                          updatePlaneDialogForm(setDialog, (current) => ({
                            ...current,
                            materializationSourcePaths: event.target.value
                              .split(/\r?\n/)
                              .map((item) => item.trim())
                              .filter(Boolean),
                          }))
                        }
                      />
                      <FieldHint message={fieldError("Source model paths are required for worker model preparation")} />
                    </label>
                    <div className="plane-form-grid">
                      <label className="field-label plane-checkbox">
                        <input
                          type="checkbox"
                          checked={form.modelWritebackEnabled}
                          onChange={bindCheck("modelWritebackEnabled")}
                        />
                        <span className="field-label-inline">Write prepared model back to storage</span>
                      </label>
                      <label className="field-label plane-checkbox">
                        <input
                          type="checkbox"
                          checked={form.modelWritebackIfMissing}
                          onChange={bindCheck("modelWritebackIfMissing")}
                        />
                        <span className="field-label-inline">Only upload if missing</span>
                      </label>
                    </div>
                    <label className="field-label">
                      <span className="field-label-title">Writeback target node</span>
                      <input
                        className="text-input"
                        list={nodeOptionsListId}
                        value={form.modelWritebackTargetNodeName}
                        onChange={bindText("modelWritebackTargetNodeName")}
                        placeholder="Defaults to source storage node"
                      />
                    </label>
                  </>
                ) : null}
                <div className="plane-form-grid">
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.targetFilename}>Target filename</InfoLabel>
                    <input
                      className="text-input"
                      value={form.modelTargetFilename}
                      onChange={bindText("modelTargetFilename")}
                    />
                  </label>
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.sha256}>SHA256</InfoLabel>
                    <input
                      className="text-input"
                      value={form.modelSha256}
                      onChange={bindText("modelSha256")}
                    />
                  </label>
                </div>
              </>
            ) : null}
          </>
        ) : (
          <div className="plane-form-section-copy">
            Compute planes use the explicit worker image and start command as the primary runtime contract.
          </div>
        )}
      </AdvancedSection>
    </>
  );
}
