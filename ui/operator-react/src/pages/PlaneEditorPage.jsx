import { useEffect, useRef } from "react";
import { useParams, useSearchParams } from "react-router";
import { CHAT_LANGUAGE_OPTIONS, EMPTY_PLANE_DIALOG } from "../app/constants.js";
import { useOperator } from "../app/OperatorContext.jsx";
import { updatePlaneDialogForm } from "../planeEditor/controls.jsx";
import { buildNewPlaneFormState } from "../planeEditor/formState.js";
import { applyLibraryModelToForm } from "../planeEditor/modelSelection.js";
import { PlaneV2FormBuilder } from "../planeEditor/PlaneV2FormBuilder.jsx";
import { validatePlaneV2Form } from "../planeEditor/validation.js";

export const PLANE_EDITOR_STEPS = [
  ["basics", "Basics", "Name and mode"],
  ["model", "Model and engine", "Runtime and model source"],
  ["features", "Features", "Skills, knowledge, browsing, voice"],
  ["advanced", "Advanced", "Tuning, placement, storage, hooks"],
];

function stepIndex(step) {
  return Math.max(0, PLANE_EDITOR_STEPS.findIndex(([key]) => key === step));
}

// The plane form with its steps, validation and save controls.
export function PlaneEditor({
  dialog,
  setDialog,
  step = "basics",
  onStepChange,
  onClose,
  onSave,
  modelLibraryItems = [],
  hostdHosts = [],
  peerLinks = null,
  skillsFactoryItems = [],
  skillsFactoryGroups = [],
  userStorageItems = [],
}) {
  const showFormBuilder = Boolean(dialog.form);
  const showValidation = Boolean(dialog.showValidation);
  const formValidation = showFormBuilder && showValidation
    ? validatePlaneV2Form(dialog.form || buildNewPlaneFormState())
    : { errors: [], warnings: [] };
  const index = stepIndex(step);
  const title = dialog.mode === "new" ? "New plane" : `Edit plane ${dialog.planeName}`;
  const editCopy = "Saving stages only the fields that you change. Other stored fields stay as they are.";
  const editorCopy = !showFormBuilder
    ? "This plane uses desired state v1. Edit its JSON and stage it in the controller. Runtime changes apply after Start plane."
    : dialog.mode === "edit" && dialog.planeState === "running"
      ? `${editCopy} You can restart the running plane right after save so that the change takes effect.`
      : dialog.mode === "edit"
        ? `${editCopy} The Advanced step shows the desired state after save.`
        : "Saving stages the desired state in the controller. The Advanced step shows the generated JSON.";
  const saveLabel = dialog.mode === "new"
    ? "Create plane"
    : dialog.planeState === "running"
      ? "Save changes"
      : "Save staged changes";

  return (
    <section className="panel page-panel plane-editor-page" aria-labelledby="plane-editor-title">
      <div className="panel-header">
        <div>
          <div className="section-label">Plane editor</div>
          <h2 id="plane-editor-title">{title}</h2>
        </div>
      </div>
      <p className="editor-copy">{editorCopy}</p>
      {showFormBuilder ? (
        <nav className="plane-editor-steps" aria-label="Plane editor steps">
          <ol>
            {PLANE_EDITOR_STEPS.map(([key, label, meta], position) => (
              <li key={key}>
                <button
                  type="button"
                  className={`plane-editor-step ${key === step ? "is-active" : ""}`}
                  aria-label={label}
                  aria-current={key === step ? "step" : undefined}
                  onClick={() => onStepChange(key)}
                >
                  <span className="plane-editor-step-number">{position + 1}</span>
                  <span className="plane-editor-step-copy">
                    <span className="plane-editor-step-title">{label}</span>
                    <span className="plane-editor-step-meta">{meta}</span>
                  </span>
                </button>
              </li>
            ))}
          </ol>
        </nav>
      ) : null}
      {dialog.error ? <div className="error-banner" role="alert">{dialog.error}</div> : null}
      {formValidation.errors.length > 0 ? (
        <div className="error-banner" role="alert">
          <strong>Form validation</strong>
          <ul className="banner-list">
            {formValidation.errors.map((item) => <li key={item}>{item}</li>)}
          </ul>
        </div>
      ) : null}
      {formValidation.warnings.length > 0 ? (
        <div className="warning-banner">
          <strong>Warnings</strong>
          <ul className="banner-list">
            {formValidation.warnings.map((item) => <li key={item}>{item}</li>)}
          </ul>
        </div>
      ) : null}
      {showFormBuilder ? (
        <PlaneV2FormBuilder
          dialog={dialog}
          setDialog={setDialog}
          languageOptions={CHAT_LANGUAGE_OPTIONS}
          modelLibraryItems={modelLibraryItems}
          hostdHosts={hostdHosts}
          peerLinks={peerLinks}
          skillsFactoryItems={skillsFactoryItems}
          skillsFactoryGroups={skillsFactoryGroups}
          userStorageItems={userStorageItems}
          showValidation={showValidation}
          step={step}
        />
      ) : null}
      {showFormBuilder && step === "advanced" ? (
        <details className="plane-advanced-section plane-generated-json-section">
          <summary className="plane-advanced-summary">Generated JSON</summary>
          <div className="plane-advanced-body">
            <label className="field-label" htmlFor="plane-editor-json">
              {dialog.mode === "edit" ? "Desired state v2 JSON after save" : "Generated desired state v2 JSON"}
            </label>
            <textarea id="plane-editor-json" className="editor-textarea" value={dialog.text} readOnly spellCheck="false" />
          </div>
        </details>
      ) : null}
      {!showFormBuilder ? (
        <>
          <label className="field-label" htmlFor="plane-editor-json">Desired state JSON</label>
          <textarea
            id="plane-editor-json"
            className="editor-textarea"
            value={dialog.text}
            onChange={(event) => setDialog((current) => ({ ...current, text: event.target.value }))}
            spellCheck="false"
          />
        </>
      ) : null}
      <div className="toolbar plane-editor-actions">
        <button className="ghost-button" type="button" onClick={onClose} disabled={dialog.busy}>
          Cancel
        </button>
        {showFormBuilder && index > 0 ? (
          <button className="ghost-button" type="button" onClick={() => onStepChange(PLANE_EDITOR_STEPS[index - 1][0])}>
            Back
          </button>
        ) : null}
        {showFormBuilder && index < PLANE_EDITOR_STEPS.length - 1 ? (
          <button className="ghost-button" type="button" onClick={() => onStepChange(PLANE_EDITOR_STEPS[index + 1][0])}>
            Next
          </button>
        ) : null}
        <button
          className="ghost-button primary-action"
          type="button"
          onClick={onSave}
          disabled={dialog.busy || formValidation.errors.length > 0}
        >
          {saveLabel}
        </button>
      </div>
    </section>
  );
}

// Route /planes/new and /planes/<name>/edit. `?step=` selects the step and
// `?model=<library path>` preselects a Model Library item.
export function PlaneEditorPage() {
  const { planeName = "" } = useParams();
  const [searchParams, setSearchParams] = useSearchParams();
  const {
    pageError,
    closePlaneEditor,
    dashboard,
    loadPlaneEditor,
    modelLibrary,
    planeDialog,
    planeNodeOptions,
    savePlaneDialog,
    setPlaneDialog,
    skillsFactory,
    userStorage,
  } = useOperator();
  const mode = planeName ? "edit" : "new";
  const requestedStep = searchParams.get("step");
  const step = PLANE_EDITOR_STEPS.some(([key]) => key === requestedStep) ? requestedStep : "basics";
  const modelPath = searchParams.get("model") || "";
  const loaded = planeDialog.open && planeDialog.mode === mode && planeDialog.planeName === planeName;
  const appliedModelRef = useRef("");

  useEffect(() => {
    loadPlaneEditor(mode, planeName);
    return () => setPlaneDialog(EMPTY_PLANE_DIALOG);
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [mode, planeName]);

  useEffect(() => {
    if (!loaded || !planeDialog.form || !modelPath || appliedModelRef.current === modelPath) {
      return;
    }
    const item = (modelLibrary.items || []).find((candidate) => candidate.path === modelPath);
    if (item) {
      appliedModelRef.current = modelPath;
      updatePlaneDialogForm(setPlaneDialog, (current) => applyLibraryModelToForm(current, item));
    }
  }, [loaded, planeDialog.form, modelPath, modelLibrary.items, setPlaneDialog]);

  if (!loaded) {
    return (
      <section className="panel page-panel" aria-labelledby="plane-editor-title">
        <h2 id="plane-editor-title">{mode === "new" ? "New plane" : `Edit plane ${planeName}`}</h2>
        {pageError ? (
          <div className="error-banner" role="alert">{pageError}</div>
        ) : (
          <div className="empty-state" role="status">Loading plane editor…</div>
        )}
      </section>
    );
  }

  return (
    <PlaneEditor
      dialog={planeDialog}
      setDialog={setPlaneDialog}
      step={step}
      onStepChange={(next) => {
        const params = new URLSearchParams(searchParams);
        params.set("step", next);
        setSearchParams(params, { replace: true });
        window.scrollTo?.({ top: 0 });
      }}
      onClose={closePlaneEditor}
      onSave={savePlaneDialog}
      modelLibraryItems={modelLibrary.items || []}
      hostdHosts={planeNodeOptions}
      peerLinks={dashboard?.peer_links || null}
      skillsFactoryItems={skillsFactory.items || []}
      skillsFactoryGroups={skillsFactory.groups || []}
      userStorageItems={userStorage.items || []}
    />
  );
}
