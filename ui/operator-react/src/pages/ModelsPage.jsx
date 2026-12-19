import { MODEL_LIBRARY_PAGE_SIZE } from "../app/constants.js";
import { isActiveModelDeletion, isModelLibraryBaseGguf, isModelLibraryVllmModelDirectory, modelLibraryJobByteSummary, modelLibraryJobProgressLabel, modelLibraryJobStatusClass, modelLibraryQuantizationOptionsForItem } from "../app/modelLibraryView.js";
import { useState } from "react";
import { Link } from "react-router";
import { useFeedback } from "../app/feedback.jsx";
import { useOperator } from "../app/OperatorContext.jsx";
import { pagePath, planeEditorPath } from "../app/routes.js";
import { ActionIcon } from "../components/ActionIcon.jsx";
import { ModelDeletionJobs } from "../components/ModelDeletionJobs.jsx";
import { EmptyState, ModelLibraryFacts, statusDot } from "../components/common.jsx";
import { MODEL_LIBRARY_QUANTIZATION_FILTERS, formatModelLibraryDisplayName, modelDownloadTransportLabel, modelLibraryJobProgress } from "../modelLibrary.js";

// Opens the plane editor with this model selected in the Model and engine step.
function UseInPlane({ item }) {
  const { navigate, planes } = useOperator();
  const [open, setOpen] = useState(false);
  const [target, setTarget] = useState("");
  const llmPlanes = planes.filter((plane) => plane.plane_mode === "llm");
  if (!open) {
    return (
      <button className="ghost-button compact-button" type="button" onClick={() => setOpen(true)}>
        Use in plane
      </button>
    );
  }
  const selectId = `use-in-plane-${item.path}`;
  return (
    <div className="use-in-plane">
      <label className="sr-only" htmlFor={selectId}>Plane for {item.name}</label>
      <select id={selectId} className="text-input" value={target} onChange={(event) => setTarget(event.target.value)}>
        <option value="">New plane</option>
        {llmPlanes.map((plane) => (
          <option key={plane.name} value={plane.name}>{plane.name}</option>
        ))}
      </select>
      <button
        className="ghost-button compact-button"
        type="button"
        onClick={() =>
          navigate(`${planeEditorPath(target ? "edit" : "new", target, "model")}&model=${encodeURIComponent(item.path)}`)
        }
      >
        Open editor
      </button>
      <button className="ghost-button compact-button" type="button" onClick={() => setOpen(false)}>
        Cancel
      </button>
    </div>
  );
}

export function ModelsPage() {
  const { act } = useFeedback();
  const {
    activeModelCount,
    activeQuantizationJobs,
    closeQuantizationDialog,
    currentModelJobPage,
    deleteModelLibraryEntry,
    deleteModelLibraryJob,
    deletionModelJobs,
    downloadModelJobs,
    enqueueModelQuantization,
    handleModelLibraryScroll,
    hasMoreModelItems,
    hideModelLibraryJob,
    modelJobPageCount,
    modelLibrary,
    modelLibraryBusy,
    modelLibraryListRef,
    modelLibraryLoadMoreRef,
    modelsNavClass,
    modelsNavLabel,
    modelsTab,
    openQuantizationDialog,
    quantizationDialog,
    quantizationFilter,
    quantizationItems,
    quantizationSearch,
    refreshModelLibrary,
    resumeModelLibraryJob,
    setModelJobPage,
    setModelsTab,
    setQuantizationDialog,
    setQuantizationFilter,
    setQuantizationSearch,
    setVisibleModelCount,
    stopModelLibraryJob,
    trainedModelDeletions,
    visibleModelItems,
    visibleModelJobs,
  } = useOperator();
  const deletingPaths = new Set([
    ...deletionModelJobs.filter(isActiveModelDeletion).map((job) => job.path),
    ...trainedModelDeletions,
  ]);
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
            detail="Use Add model to download a model into the library."
          />
        ) : (
          visibleModelItems.map((item) => {
            const deleting = deletingPaths.has(item.path);
            return (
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
                <UseInPlane item={item} />
                <button
                  className="ghost-button compact-button danger-button"
                  type="button"
                  disabled={modelLibraryBusy !== "" || item.deletable === false || deleting}
                  onClick={() => deleteModelLibraryEntry(item)}
                >
                  {deleting ? "Deleting" : "Delete"}
                </button>
              </div>
            </article>
            );
          })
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
                  {job.transport ? <div>{modelDownloadTransportLabel(job.transport)}</div> : null}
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
              onClick={() => act(refreshModelLibrary)}
            >
              Refresh models
            </button>
            <Link className="ghost-button" to={`${pagePath("models")}/add`}>
              Add model
            </Link>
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
            ["downloads", "Downloads", "Download queue"],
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
          <div className="models-page-stack">
            {deletionModelJobs.length > 0 ? (
              <ModelDeletionJobs jobs={deletionModelJobs} busy={modelLibraryBusy !== ""}
                onHide={hideModelLibraryJob} onRemove={deleteModelLibraryJob} />
            ) : null}
            {renderLibraryCatalog()}
          </div>
        ) : null}
        {modelsTab === "downloads" ? (
          <div className="models-page-stack">
            {renderDownloadJobs()}
          </div>
        ) : null}
        {modelsTab === "quantization" ? renderQuantizationTab() : null}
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
