import { fetchJson, trainingPath } from "../app/api.js";
import { MODEL_LIBRARY_PAGE_SIZE } from "../app/constants.js";
import { isModelLibraryBaseGguf, isModelLibraryVllmModelDirectory, modelLibraryJobByteSummary, modelLibraryJobProgressLabel, modelLibraryJobStatusClass, modelLibraryQuantizationOptionsForItem } from "../app/modelLibraryView.js";
import { useOperator } from "../app/OperatorContext.jsx";
import { ActionIcon } from "../components/ActionIcon.jsx";
import { EmptyState, ModelLibraryFacts, statusDot } from "../components/common.jsx";
import { MODEL_LIBRARY_FORMAT_OPTIONS, MODEL_LIBRARY_QUANTIZATION_FILTERS, detectModelSourceFormat, formatModelLibraryDisplayName, modelLibraryJobProgress } from "../modelLibrary.js";
import { hostObservationItemsFromPayload } from "../telemetryHostObservations.js";
import TrainingWorkspace from "../TrainingWorkspace.jsx";

export function ModelsPage() {
  const {
    activeModelCount,
    activeQuantizationJobs,
    authState,
    closeQuantizationDialog,
    currentModelJobPage,
    deleteModelLibraryEntry,
    deleteModelLibraryJob,
    downloadModelJobs,
    enqueueModelLibraryDownload,
    enqueueModelQuantization,
    globalHostObservations,
    handleModelLibraryScroll,
    hasMoreModelItems,
    hideModelLibraryJob,
    hostObservations,
    modelDownloadForm,
    modelJobPageCount,
    modelLibrary,
    modelLibraryBusy,
    modelLibraryListRef,
    modelLibraryLoadMoreRef,
    modelsNavClass,
    modelsNavLabel,
    modelsTab,
    openQuantizationDialog,
    planeNodeOptions,
    quantizationDialog,
    quantizationFilter,
    quantizationItems,
    quantizationSearch,
    refreshModelLibrary,
    refreshTrainingJobs,
    resumeModelLibraryJob,
    setModelDownloadForm,
    setModelJobPage,
    setModelsTab,
    setQuantizationDialog,
    setQuantizationFilter,
    setQuantizationSearch,
    setTrainingView,
    setVisibleModelCount,
    stopModelLibraryJob,
    storageModelNodes,
    trainingJobs,
    visibleModelItems,
    visibleModelJobs,
  } = useOperator();
  const detectedSourceFormat = modelDownloadForm.sourceRepo.trim()
    ? "model-directory"
    : detectModelSourceFormat(modelDownloadForm.sourceUrls);
  const renderLibraryCatalog = () => (
    <div className="subpanel models-catalog-panel">
      <div className="subpanel-header">
        <div>
          <div className="section-label">Catalog</div>
          <h3>Models</h3>
        </div>
        <div className={`tag ${modelsNavClass}`}>
          {statusDot(modelsNavClass)}
          <span>{modelsNavLabel}</span>
        </div>
      </div>
      <div className="models-catalog-meta">
        <span>Loaded {visibleModelItems.length} of {activeModelCount}</span>
        <span>Scroll to load the next page of tracked artifacts.</span>
      </div>
      <div
        className={`list-column model-library-list model-library-list-expanded ${
            (modelLibrary.items || []).length === 0 ? "model-library-list-empty" : ""
          }`}
        ref={modelLibraryListRef}
        onScroll={handleModelLibraryScroll}
      >
        {(modelLibrary.items || []).length === 0 ? (
          <EmptyState
            title="No discovered models"
            detail="Add a model URL below or use local_path to seed the library."
          />
        ) : (
          visibleModelItems.map((item) => (
            <article className="list-card" key={item.path}>
              <div className="card-row">
                <strong>{item.name}</strong>
              </div>
              <ModelLibraryFacts item={item} />
              <div className="list-detail">
                <div>{item.path}</div>
                <div>root {item.root || "n/a"}</div>
                {Array.isArray(item.referenced_by) && item.referenced_by.length > 0 ? (
                  <div>used by {item.referenced_by.join(", ")}</div>
                ) : (
                  <div>not referenced by any plane</div>
                )}
              </div>
              <div className="toolbar">
                <button
                  className="ghost-button compact-button danger-button"
                  type="button"
                  disabled={modelLibraryBusy !== "" || item.deletable === false}
                  onClick={() => deleteModelLibraryEntry(item)}
                >
                  Delete
                </button>
              </div>
            </article>
          ))
        )}
        {hasMoreModelItems ? (
          <div
            ref={modelLibraryLoadMoreRef}
            className="model-library-scroll-sentinel"
            aria-hidden="true"
          />
        ) : null}
      </div>
      {hasMoreModelItems ? (
        <div className="toolbar">
          <button
            className="ghost-button"
            type="button"
            onClick={() =>
              setVisibleModelCount((current) =>
                Math.min(activeModelCount, current + MODEL_LIBRARY_PAGE_SIZE),
              )
            }
          >
            Load more
          </button>
        </div>
      ) : null}
    </div>
  );

  const renderDownloadJobs = () => (
    <div className="subpanel models-jobs-panel">
      <div className="subpanel-header">
        <div>
          <div className="section-label">Queue</div>
          <h3>Download jobs</h3>
        </div>
      </div>
      {downloadModelJobs.length > 0 ? (
        <>
          <div className="models-catalog-meta model-job-pagination-meta">
            <span>
              Showing {visibleModelJobs.length} of {downloadModelJobs.length}
            </span>
            <span>
              Page {currentModelJobPage + 1} of {modelJobPageCount}
            </span>
          </div>
          <div className="list-column model-library-jobs model-library-jobs-expanded">
            {visibleModelJobs.map((job) => (
              <article className="list-card" key={job.id}>
                <div className="card-row">
                  <strong>{job.model_id || job.id}</strong>
                  <span className={`tag ${modelLibraryJobStatusClass(job.status)}`}>{job.status}</span>
                </div>
                <div className="list-detail">
                  <div>{job.target_root}{job.target_subdir ? `/${job.target_subdir}` : ""}</div>
                  {job.detected_source_format || job.desired_output_format ? (
                    <div>
                      {job.detected_source_format || "unknown"} -&gt;{" "}
                      {job.desired_output_format || "unknown"}
                    </div>
                  ) : null}
                  <div>{modelLibraryJobByteSummary(job)}</div>
                  {job.phase && job.phase !== job.status ? <div>phase {job.phase}</div> : null}
                  {job.current_item ? <div>{job.current_item}</div> : null}
                  {job.error_message ? <div>{job.error_message}</div> : null}
                </div>
                <div className="model-job-progress">
                  <div className="model-job-progress-meta">
                    <span>{modelLibraryJobProgressLabel(job)}</span>
                    {modelLibraryJobProgress(job) !== null ? (
                      <span>{Math.round(modelLibraryJobProgress(job))}%</span>
                    ) : (
                      <span>{job.status}</span>
                    )}
                  </div>
                  <progress
                    className="model-job-progress-bar"
                    value={
                      modelLibraryJobProgress(job) === null ? undefined : modelLibraryJobProgress(job)
                    }
                    max="100"
                    aria-label={modelLibraryJobProgressLabel(job)}
                  />
                </div>
                <div className="toolbar model-job-toolbar">
                  <button
                    className="ghost-button"
                    type="button"
                    disabled={modelLibraryBusy !== "" || job.can_stop !== true}
                    onClick={() => stopModelLibraryJob(job)}
                  >
                    Stop
                  </button>
                  <button
                    className="ghost-button"
                    type="button"
                    disabled={modelLibraryBusy !== "" || job.can_resume !== true}
                    onClick={() => resumeModelLibraryJob(job)}
                  >
                    Resume
                  </button>
                  <button
                    className="ghost-button"
                    type="button"
                    disabled={modelLibraryBusy !== "" || job.can_hide !== true}
                    onClick={() => hideModelLibraryJob(job)}
                  >
                    Hide
                  </button>
                  <button
                    className="ghost-button danger-button"
                    type="button"
                    disabled={modelLibraryBusy !== "" || job.can_delete !== true}
                    onClick={() => deleteModelLibraryJob(job)}
                  >
                    Delete
                  </button>
                </div>
              </article>
            ))}
          </div>
          {modelJobPageCount > 1 ? (
            <div className="toolbar model-job-pagination">
              <button
                className="ghost-button"
                type="button"
                disabled={currentModelJobPage <= 0}
                onClick={() => setModelJobPage((current) => Math.max(0, current - 1))}
              >
                Previous
              </button>
              <button
                className="ghost-button"
                type="button"
                disabled={currentModelJobPage >= modelJobPageCount - 1}
                onClick={() =>
                  setModelJobPage((current) =>
                    Math.min(modelJobPageCount - 1, current + 1),
                  )
                }
              >
                Next
              </button>
            </div>
          ) : null}
        </>
      ) : (
        <EmptyState
          title="No queued downloads"
          detail="Visible download jobs will appear here while they are running or after they finish."
        />
      )}
    </div>
  );

  const renderDownloadForm = () => (
    <div className="subpanel">
      <div className="subpanel-header">
        <div>
          <div className="section-label">Add model</div>
          <h3>Queue download</h3>
        </div>
      </div>
      <label className="field-label" htmlFor="model-target-root">
        Target root
      </label>
      <input
        id="model-target-root"
        className="text-input"
        type="text"
        value={modelDownloadForm.targetRoot}
        onChange={(event) =>
          setModelDownloadForm((current) => ({
            ...current,
            targetRoot: event.target.value,
            targetSelectionTouched: true,
          }))
        }
        placeholder="/abs/path/to/model/library"
        disabled={Boolean(modelDownloadForm.targetNodeName)}
        spellCheck="false"
      />
      <label className="field-label" htmlFor="model-target-node">
        Storage node
      </label>
      <select
        id="model-target-node"
        className="text-input"
        value={modelDownloadForm.targetNodeName}
        onChange={(event) =>
          setModelDownloadForm((current) => ({
            ...current,
            targetNodeName: event.target.value,
            targetRoot: event.target.value ? "" : current.targetRoot,
            targetSelectionTouched: true,
          }))
        }
      >
        <option value="">Manual target root</option>
        {storageModelNodes.map((node) => (
          <option key={node.node_name} value={node.node_name}>
            {node.node_name} - {node.storage_root}
          </option>
        ))}
      </select>
      <label className="field-label" htmlFor="model-target-subdir">
        Target subdir
      </label>
      <input
        id="model-target-subdir"
        className="text-input"
        type="text"
        value={modelDownloadForm.targetSubdir}
        onChange={(event) =>
          setModelDownloadForm((current) => ({ ...current, targetSubdir: event.target.value }))
        }
        placeholder="Qwen/Qwen3.5-122B-A10B-FP8"
        spellCheck="false"
      />
      <label className="field-label" htmlFor="model-id-input">
        Model id
      </label>
      <input
        id="model-id-input"
        className="text-input"
        type="text"
        value={modelDownloadForm.modelId}
        onChange={(event) =>
          setModelDownloadForm((current) => ({ ...current, modelId: event.target.value }))
        }
        placeholder="Qwen/Qwen3.5-122B-A10B-FP8"
        spellCheck="false"
      />
      <label className="field-label" htmlFor="model-source-urls">
        Source URL(s)
      </label>
      <textarea
        id="model-source-urls"
        className="editor-textarea model-source-textarea"
        value={modelDownloadForm.sourceUrls}
        onChange={(event) =>
          setModelDownloadForm((current) => ({ ...current, sourceUrls: event.target.value }))
        }
        placeholder="One URL per line. Leave empty when using Hugging Face repo."
      />
      <label className="field-label" htmlFor="model-source-repo">
        Hugging Face repo
      </label>
      <input
        id="model-source-repo"
        className="text-input"
        type="text"
        value={modelDownloadForm.sourceRepo}
        onChange={(event) =>
          setModelDownloadForm((current) => ({
            ...current,
            sourceRepo: event.target.value,
            format: current.formatLocked ? current.format : "model-directory",
          }))
        }
        placeholder="InternScience/Agents-A1"
        spellCheck="false"
      />
      <label className="field-label" htmlFor="model-source-revision">
        Hugging Face revision
      </label>
      <input
        id="model-source-revision"
        className="text-input"
        type="text"
        value={modelDownloadForm.sourceRevision}
        onChange={(event) =>
          setModelDownloadForm((current) => ({ ...current, sourceRevision: event.target.value }))
        }
        placeholder="main"
        spellCheck="false"
      />
      <div className="plane-form-section-meta">
        Detected source format: {detectedSourceFormat}
      </div>
      <label className="field-label" htmlFor="model-format-select">
        Format
      </label>
      <select
        id="model-format-select"
        className="text-input"
        value={modelDownloadForm.format}
        onChange={(event) =>
          setModelDownloadForm((current) => ({
            ...current,
            format: event.target.value,
            formatLocked: true,
          }))
        }
      >
        {modelDownloadForm.format === "unknown" ? (
          <option value="unknown">Auto detect</option>
        ) : null}
        {MODEL_LIBRARY_FORMAT_OPTIONS.map((option) => (
          <option key={option.value} value={option.value}>
            {option.label}
          </option>
        ))}
      </select>
      <div className="plane-form-section-meta">
        Source files keeps safetensors bundles unchanged. GGUF conversion retains only the
        base GGUF. Use the Quantization tab for post-download quantization variants.
      </div>
      <div className="toolbar">
        <button
          className="ghost-button"
          type="button"
          disabled={
            modelLibraryBusy !== "" ||
            (!modelDownloadForm.targetRoot.trim() &&
              !modelDownloadForm.targetNodeName.trim()) ||
            (!modelDownloadForm.sourceUrls.trim() && !modelDownloadForm.sourceRepo.trim())
          }
          onClick={enqueueModelLibraryDownload}
        >
          Download model
        </button>
      </div>
    </div>
  );

  const renderQuantizationTab = () => (
    <div className="models-page-stack">
      <div className="subpanel">
        <div className="subpanel-header">
          <div>
            <div className="section-label">Quantization</div>
            <h3>Model artifacts</h3>
          </div>
        </div>
        <div className="models-quantization-toolbar">
          <input
            className="text-input"
            type="text"
            value={quantizationSearch}
            onChange={(event) => setQuantizationSearch(event.target.value)}
            placeholder="Search quantizable models"
            spellCheck="false"
          />
          <div className="models-quantization-filters" role="toolbar" aria-label="Quantization filters">
            <button
              className={`ghost-button compact-button ${quantizationFilter === "all" ? "warning-button" : ""}`}
              type="button"
              onClick={() => setQuantizationFilter("all")}
            >
              All
            </button>
            {MODEL_LIBRARY_QUANTIZATION_FILTERS.map((option) => (
              <button
                className={`ghost-button compact-button ${
                    quantizationFilter === option ? "warning-button" : ""
                  }`}
                type="button"
                key={option}
                onClick={() => setQuantizationFilter(option)}
              >
                {option}
              </button>
            ))}
          </div>
        </div>
        {activeQuantizationJobs.length > 0 ? (
          <div className="models-quantization-progress">
            {activeQuantizationJobs.map((job) => (
              <article className="list-card" key={job.id}>
                <div className="card-row">
                  <strong>{job.model_id || job.id}</strong>
                  <span className={`tag ${modelLibraryJobStatusClass(job.status)}`}>{job.phase || job.status}</span>
                </div>
                <div className="list-detail">
                  <div>{job.current_item || "quantizing"}</div>
                  {job.error_message ? <div>{job.error_message}</div> : null}
                </div>
                <div className="model-job-progress">
                  <div className="model-job-progress-meta">
                    <span>{modelLibraryJobProgressLabel(job)}</span>
                    {modelLibraryJobProgress(job) !== null ? (
                      <span>{Math.round(modelLibraryJobProgress(job))}%</span>
                    ) : (
                      <span>{job.status}</span>
                    )}
                  </div>
                  <progress
                    className="model-job-progress-bar"
                    value={modelLibraryJobProgress(job) === null ? undefined : modelLibraryJobProgress(job)}
                    max="100"
                    aria-label={modelLibraryJobProgressLabel(job)}
                  />
                </div>
              </article>
            ))}
          </div>
        ) : null}
        <div className={`list-column model-library-list model-library-list-expanded ${
            quantizationItems.length === 0 ? "model-library-list-empty" : ""
          }`}>
          {quantizationItems.length === 0 ? (
            <EmptyState
              title="No quantizable models match"
              detail="Download or convert a base GGUF model, or register a vLLM model directory, then launch quantization from this tab."
            />
          ) : (
            quantizationItems.map((item) => {
              const canQuantize = isModelLibraryBaseGguf(item) || isModelLibraryVllmModelDirectory(item);
              const quantizationActionLabel = isModelLibraryVllmModelDirectory(item)
                ? "Create FP8 scales"
                : "Quantize";
              return (
                <article className="list-card" key={item.path}>
                  <div className="card-row">
                    <strong>{formatModelLibraryDisplayName(item)}</strong>
                  </div>
                  <ModelLibraryFacts item={item} />
                  <div className="list-detail">
                    <div>{item.path}</div>
                    {item.quantized_from_path ? <div>derived from {item.quantized_from_path}</div> : null}
                    {Array.isArray(item.referenced_by) && item.referenced_by.length > 0 ? (
                      <div>used by {item.referenced_by.join(", ")}</div>
                    ) : (
                      <div>not referenced by any plane</div>
                    )}
                  </div>
                  <div className="toolbar">
                    <button
                      className="ghost-button"
                      type="button"
                      disabled={modelLibraryBusy !== "" || !canQuantize}
                      onClick={() => openQuantizationDialog(item)}
                      title={
                        isModelLibraryVllmModelDirectory(item)
                          ? "Generate vLLM FP8 scale artifact through the NAIM quantization queue"
                          : canQuantize
                            ? "Create a new GGUF quantization variant"
                            : "Only base GGUF models and vLLM model directories can be quantized"
                      }
                    >
                      {canQuantize ? quantizationActionLabel : "Base only"}
                    </button>
                  </div>
                </article>
              );
            })
          )}
        </div>
      </div>
    </div>
  );

  const renderTrainingTab = () => (
    <TrainingWorkspace canManage={["admin", "training_operator"].includes(authState.user?.role)} canRegister={authState.user?.role === "admin"} jobs={trainingJobs} nodes={planeNodeOptions} models={modelLibrary.items}
      observations={hostObservationItemsFromPayload(globalHostObservations || hostObservations)}
      fetchJson={fetchJson} path={trainingPath} refreshJobs={refreshTrainingJobs} onViewChange={setTrainingView} />
  );

  return (
    <>
      <section className="panel page-panel models-page-panel">
        <div className="panel-header">
          <div>
            <div className="section-label">Models</div>
            <h2>Model Library</h2>
          </div>
          <div className="toolbar">
            <button
              className="ghost-button"
              type="button"
              disabled={modelLibraryBusy !== ""}
              onClick={() => Promise.all([
                refreshModelLibrary(),
                refreshTrainingJobs(),
              ])}
            >
              Refresh models
            </button>
          </div>
        </div>
        <div className="page-copy">
          Manage discovered model artifacts, queue downloads, and create GGUF
          quantization variants or vLLM FP8 scale artifacts.
        </div>
        <div className="tab-strip" role="tablist" aria-label="Models tabs">
          {[
            ["library", "Library", "Catalog and model actions"],
            ["quantization", "Quantization", "GGUF and vLLM post-processing"],
            ["downloads", "Downloads", "Queue and Add Model"],
            ["training", "Training", "Fine-tuning and adapters"],
          ].map(([value, title, meta]) => (
            <button
              key={value}
              className={`tab-button ${modelsTab === value ? "is-active" : ""}`}
              type="button"
              role="tab"
              aria-selected={modelsTab === value}
              onClick={() => setModelsTab(value)}
            >
              <span className="tab-button-title">{title}</span>
              <span className="tab-button-meta">{meta}</span>
            </button>
          ))}
        </div>
        {modelsTab === "library" ? (
          <div className="models-page-stack">{renderLibraryCatalog()}</div>
        ) : null}
        {modelsTab === "downloads" ? (
          <div className="models-page-grid">
            {renderDownloadJobs()}
            {renderDownloadForm()}
          </div>
        ) : null}
        {modelsTab === "quantization" ? renderQuantizationTab() : null}
        {modelsTab === "training" ? renderTrainingTab() : null}
      </section>
      {quantizationDialog.open ? (
        <div className="modal-backdrop" role="presentation" onClick={closeQuantizationDialog}>
          <div
            className="modal-card quantization-modal"
            role="dialog"
            aria-modal="true"
            aria-labelledby="quantization-dialog-title"
            onClick={(event) => event.stopPropagation()}
          >
            <div className="panel-header">
              <div>
                <div className="section-label">Quantization</div>
                <h2 id="quantization-dialog-title">
                  {formatModelLibraryDisplayName(quantizationDialog.item)}
                </h2>
              </div>
              <button
                className="ghost-button compact-button icon-button"
                type="button"
                onClick={closeQuantizationDialog}
                title="Close quantization dialog"
                aria-label="Close quantization dialog"
              >
                <ActionIcon kind="close" />
              </button>
            </div>
            <div className="list-detail">
              <div>{quantizationDialog.item?.path}</div>
              <div>
                {isModelLibraryVllmModelDirectory(quantizationDialog.item)
                  ? "Generate a vLLM FP8 scale artifact through the NAIM quantization queue."
                  : "Select the GGUF quantization type to generate."}
              </div>
            </div>
            <label className="field-label" htmlFor="quantization-type-select">
              Quantization type
            </label>
            <select
              id="quantization-type-select"
              className="text-input"
              value={quantizationDialog.quantization}
              onChange={(event) =>
                setQuantizationDialog((current) => ({
                  ...current,
                  quantization: event.target.value,
                }))
              }
            >
              {modelLibraryQuantizationOptionsForItem(quantizationDialog.item).map((quantization) => (
                <option key={quantization} value={quantization}>
                  {quantization}
                </option>
              ))}
            </select>
            <div className="toolbar">
              <button
                className="ghost-button"
                type="button"
                disabled={modelLibraryBusy !== ""}
                onClick={enqueueModelQuantization}
              >
                Apply
              </button>
              <button
                className="ghost-button danger-button"
                type="button"
                disabled={modelLibraryBusy !== ""}
                onClick={closeQuantizationDialog}
              >
                Cancel
              </button>
            </div>
          </div>
        </div>
      ) : null}
    </>
  );
}
