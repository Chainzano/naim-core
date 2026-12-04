import { useEffect, useState } from "react";
import { Link, useNavigate } from "react-router";
import { compactBytes } from "../app/format.js";
import {
  deriveModelTarget,
  fetchHuggingFaceRepo,
  ggufVariants,
  huggingFaceFileUrl,
  parseHuggingFaceRepo,
} from "../app/huggingFace.js";
import { useOperator } from "../app/OperatorContext.jsx";
import { pagePath } from "../app/routes.js";
import { HuggingFaceToken } from "../components/HuggingFaceToken.jsx";
import { MODEL_DOWNLOAD_TRANSPORT_OPTIONS, MODEL_LIBRARY_FORMAT_OPTIONS, detectModelSourceFormat } from "../modelLibrary.js";

const WHOLE_REPOSITORY = "__repository__";

function RepoCheckStatus({ check, connected }) {
  if (check.state === "idle") {
    return null;
  }
  if (check.state === "checking") {
    return <div className="list-detail" role="status">Checking the repository on Hugging Face…</div>;
  }
  if (check.state === "error") {
    return (
      <div className="warning-banner" role="status">
        Could not check the repository: {check.error}. You can still queue the download.
      </div>
    );
  }
  if (!check.result.found) {
    return (
      <div className="error-banner" role="alert">
        Hugging Face has no public model with this name. Check the name, or connect an account that can read a
        private repository.
      </div>
    );
  }
  const gated = check.result.gated;
  return (
    <div className={gated && !connected ? "warning-banner" : "success-banner"} role="status">
      {gated
        ? connected
          ? "Gated repository. The connected account must accept the access terms on the model page."
          : "Gated repository. Connect a Hugging Face account that accepted the access terms."
        : "Public repository. No access terms."}
      {` ${check.result.siblings.length} files.`}
    </div>
  );
}

// Route /models/add: queue a model download into the Model Library.
export function AddModelPage() {
  const navigate = useNavigate();
  const {
    enqueueModelLibraryDownload,
    huggingFaceAuth,
    modelDownloadForm,
    modelLibraryBusy,
    setModelDownloadForm,
    storageModelNodes,
  } = useOperator();
  const [sourceKind, setSourceKind] = useState("huggingface");
  const [repoInput, setRepoInput] = useState(modelDownloadForm.sourceRepo || "");
  const [variant, setVariant] = useState(WHOLE_REPOSITORY);
  const [check, setCheck] = useState({ state: "idle", result: null, error: "" });
  const { repo } = parseHuggingFaceRepo(repoInput);
  const revision = modelDownloadForm.sourceRevision.trim() || "main";
  const variants = check.state === "done" && check.result.found ? ggufVariants(check.result.siblings) : [];

  const updateForm = (patch) => setModelDownloadForm((current) => ({ ...current, ...patch }));

  // A storage node is the default target when one is connected.
  useEffect(() => {
    if (!modelDownloadForm.targetNodeName && !modelDownloadForm.targetSelectionTouched && storageModelNodes.length > 0) {
      updateForm({ targetNodeName: String(storageModelNodes[0].node_name), targetRoot: "" });
    }
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [storageModelNodes.length, modelDownloadForm.targetNodeName, modelDownloadForm.targetSelectionTouched]);

  // Check the repository shortly after the name stops changing.
  useEffect(() => {
    if (sourceKind !== "huggingface" || !repo) {
      setCheck({ state: "idle", result: null, error: "" });
      return undefined;
    }
    const controller = new AbortController();
    const timer = window.setTimeout(async () => {
      setCheck({ state: "checking", result: null, error: "" });
      try {
        const result = await fetchHuggingFaceRepo(repo, revision, { signal: controller.signal });
        setCheck({ state: "done", result, error: "" });
      } catch (error) {
        if (!controller.signal.aborted) {
          setCheck({ state: "error", result: null, error: error.message || String(error) });
        }
      }
    }, 400);
    return () => {
      controller.abort();
      window.clearTimeout(timer);
    };
  }, [sourceKind, repo, revision]);

  // The selected source sets the download fields, the model id and the folder.
  useEffect(() => {
    if (sourceKind !== "huggingface") {
      return;
    }
    const selected = variants.find((item) => item.key === variant);
    const target = deriveModelTarget(repo, selected?.quantization || "");
    updateForm({
      sourceRepo: selected ? "" : repo,
      sourceUrls: selected ? selected.files.map((file) => huggingFaceFileUrl(repo, revision, file)).join("\n") : "",
      format: selected ? "gguf" : "model-directory",
      formatLocked: Boolean(selected),
      modelId: target.modelId,
      targetSubdir: target.subdir,
    });
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [sourceKind, repo, variant, revision, variants.length]);

  const hasTarget = Boolean(modelDownloadForm.targetNodeName.trim() || modelDownloadForm.targetRoot.trim());
  const hasSource = sourceKind === "huggingface"
    ? Boolean(repo) && !(check.state === "done" && !check.result.found)
    : Boolean(modelDownloadForm.sourceUrls.trim());

  async function submit(event) {
    event.preventDefault();
    if (await enqueueModelLibraryDownload()) {
      setRepoInput("");
      setVariant(WHOLE_REPOSITORY);
      navigate(`${pagePath("models")}?tab=downloads`);
    }
  }

  return (
    <section className="panel page-panel add-model-page" aria-labelledby="add-model-title">
      <div className="panel-header">
        <div>
          <div className="section-label">Models</div>
          <h2 id="add-model-title">Add model</h2>
        </div>
        <Link className="ghost-button" to={pagePath("models")}>Model library</Link>
      </div>
      <div className="page-copy">
        NAIM downloads the model to a storage node and sends it to an execution node when a plane needs it.
      </div>
      <form className="add-model-form" onSubmit={submit}>
        <fieldset className="add-model-source">
          <legend className="field-label">Source</legend>
          <label className="radio-row">
            <input type="radio" name="model-source-kind" value="huggingface" checked={sourceKind === "huggingface"}
              onChange={() => setSourceKind("huggingface")} />
            Hugging Face repository
          </label>
          <label className="radio-row">
            <input type="radio" name="model-source-kind" value="urls" checked={sourceKind === "urls"}
              onChange={() => {
                setSourceKind("urls");
                updateForm({ sourceRepo: "", sourceUrls: "", format: "unknown", formatLocked: false, transport: "xet" });
              }} />
            Direct file URLs
          </label>
        </fieldset>

        {sourceKind === "huggingface" ? (
          <section className="subpanel" aria-labelledby="add-model-repo-title">
            <h3 id="add-model-repo-title">1. Repository</h3>
            <label className="field-label" htmlFor="model-source-repo">Hugging Face repository</label>
            <input
              id="model-source-repo"
              className="text-input"
              type="text"
              value={repoInput}
              onChange={(event) => {
                setRepoInput(event.target.value);
                setVariant(WHOLE_REPOSITORY);
                // An address with /tree/<revision> sets the revision.
                const pasted = parseHuggingFaceRepo(event.target.value).revision;
                if (pasted) {
                  updateForm({ sourceRevision: pasted });
                }
              }}
              placeholder="Qwen/Qwen3-8B-GGUF or https://huggingface.co/Qwen/Qwen3-8B-GGUF"
              spellCheck="false"
              aria-describedby="model-source-repo-help"
            />
            <div className="list-detail" id="model-source-repo-help">
              {repoInput && !repo ? "Use the form owner/name." : "Paste the repository name or its address."}
            </div>
            <label className="field-label" htmlFor="model-source-revision">Revision</label>
            <input
              id="model-source-revision"
              className="text-input"
              type="text"
              value={modelDownloadForm.sourceRevision}
              onChange={(event) => updateForm({ sourceRevision: event.target.value })}
              placeholder="main"
              spellCheck="false"
            />
            <label className="field-label" htmlFor="model-download-transport">Download method</label>
            <select
              id="model-download-transport"
              className="text-input"
              value={modelDownloadForm.transport}
              onChange={(event) => updateForm({ transport: event.target.value })}
              aria-describedby="model-download-transport-help"
            >
              {MODEL_DOWNLOAD_TRANSPORT_OPTIONS.map((option) => (
                <option key={option.value} value={option.value}>{option.label}</option>
              ))}
            </select>
            <div className="list-detail" id="model-download-transport-help">
              {modelDownloadForm.transport === "http"
                ? "curl downloads each file and continues a stopped download from the partial file."
                : "The hf client downloads the files. A stopped download starts the file again."}
            </div>
            <RepoCheckStatus check={check} connected={huggingFaceAuth.connected} />
            <details className="add-model-token" open={check.state === "done" && Boolean(check.result.gated) && !huggingFaceAuth.connected}>
              <summary>
                Hugging Face account: {huggingFaceAuth.connected ? `connected as ${huggingFaceAuth.username}` : "not connected"}
              </summary>
              <HuggingFaceToken headingLevel={4} />
            </details>
          </section>
        ) : (
          <section className="subpanel" aria-labelledby="add-model-urls-title">
            <h3 id="add-model-urls-title">1. Files</h3>
            <label className="field-label" htmlFor="model-source-urls">Source URL(s)</label>
            <textarea
              id="model-source-urls"
              className="editor-textarea model-source-textarea"
              value={modelDownloadForm.sourceUrls}
              onChange={(event) => updateForm({ sourceUrls: event.target.value })}
              placeholder="One URL per line"
            />
            <div className="plane-form-section-meta">
              Detected source format: {detectModelSourceFormat(modelDownloadForm.sourceUrls)}
            </div>
            <label className="field-label" htmlFor="model-format-select">Format</label>
            <select
              id="model-format-select"
              className="text-input"
              value={modelDownloadForm.format}
              onChange={(event) => updateForm({ format: event.target.value, formatLocked: true })}
            >
              {modelDownloadForm.format === "unknown" ? <option value="unknown">Auto detect</option> : null}
              {MODEL_LIBRARY_FORMAT_OPTIONS.map((option) => (
                <option key={option.value} value={option.value}>{option.label}</option>
              ))}
            </select>
          </section>
        )}

        {sourceKind === "huggingface" && variants.length > 0 ? (
          <section className="subpanel" aria-labelledby="add-model-variant-title">
            <h3 id="add-model-variant-title">2. Files and quantization</h3>
            <fieldset className="add-model-variants">
              <legend className="sr-only">Files to download</legend>
              <label className="radio-row">
                <input type="radio" name="model-variant" checked={variant === WHOLE_REPOSITORY}
                  onChange={() => setVariant(WHOLE_REPOSITORY)} />
                Whole repository
              </label>
              {variants.map((item) => (
                <label className="radio-row" key={item.key}>
                  <input type="radio" name="model-variant" checked={variant === item.key}
                    onChange={() => setVariant(item.key)} />
                  <span>{item.quantization}</span>
                  <small className="list-detail">
                    {item.files.length > 1 ? `${item.files.length} files` : item.files[0]}
                    {item.size ? ` · ${compactBytes(item.size)}` : ""}
                  </small>
                </label>
              ))}
            </fieldset>
          </section>
        ) : null}

        <section className="subpanel" aria-labelledby="add-model-target-title">
          <h3 id="add-model-target-title">{sourceKind === "huggingface" && variants.length > 0 ? "3." : "2."} Library entry</h3>
          <label className="field-label" htmlFor="model-id-input">Model id</label>
          <input
            id="model-id-input"
            className="text-input"
            type="text"
            value={modelDownloadForm.modelId}
            onChange={(event) => updateForm({ modelId: event.target.value })}
            spellCheck="false"
          />
          <label className="field-label" htmlFor="model-target-subdir">Folder in the Model Library</label>
          <input
            id="model-target-subdir"
            className="text-input"
            type="text"
            value={modelDownloadForm.targetSubdir}
            onChange={(event) => updateForm({ targetSubdir: event.target.value })}
            spellCheck="false"
          />
          <label className="field-label" htmlFor="model-target-node">Storage node</label>
          <select
            id="model-target-node"
            className="text-input"
            value={modelDownloadForm.targetNodeName}
            onChange={(event) =>
              updateForm({
                targetNodeName: event.target.value,
                targetRoot: event.target.value ? "" : modelDownloadForm.targetRoot,
                targetSelectionTouched: true,
              })
            }
          >
            <option value="">Manual target root</option>
            {storageModelNodes.map((node) => (
              <option key={node.node_name} value={node.node_name}>
                {node.node_name} - {node.storage_root}
              </option>
            ))}
          </select>
          {!modelDownloadForm.targetNodeName ? (
            <>
              <label className="field-label" htmlFor="model-target-root">Target root</label>
              <input
                id="model-target-root"
                className="text-input"
                type="text"
                value={modelDownloadForm.targetRoot}
                onChange={(event) => updateForm({ targetRoot: event.target.value, targetSelectionTouched: true })}
                placeholder="/abs/path/to/model/library"
                spellCheck="false"
              />
            </>
          ) : null}
        </section>

        <div className="toolbar">
          <Link className="ghost-button" to={pagePath("models")}>Cancel</Link>
          <button className="ghost-button primary-action" type="submit" disabled={modelLibraryBusy !== "" || !hasTarget || !hasSource}>
            {modelLibraryBusy === "download" ? "Queueing…" : "Queue download"}
          </button>
        </div>
      </form>
    </section>
  );
}
