import { useEffect, useMemo, useRef, useState } from "react";
import { useParams, useSearchParams } from "react-router";
import { EMPTY_PLANE_DIALOG } from "../app/constants.js";
import { useOperator } from "../app/OperatorContext.jsx";
import { toRequestJson } from "../planeEditor/formPatch.js";
import { PlaneForm } from "../planeEditor/PlaneForm.jsx";
import { changePlane } from "../planeEditor/planeDialog.js";
import { modelTemplate } from "../planeEditor/modelTemplate.js";
import { formSchema, messagePath, pathTitle, schemaErrors } from "../planeEditor/planeSchema.js";
import { valueAt, withPlaneModel } from "../planeEditor/planeState.js";
import { PLANE_EDITOR_STEPS, stepOfSection } from "../planeEditor/presentation.js";

function stepIndex(step) {
  return Math.max(0, PLANE_EDITOR_STEPS.findIndex(([key]) => key === step));
}

// Moves to the field of an error, or to the nearest section that is visible.
// Returns false when the step of the field is not on the page yet.
function focusField(path) {
  for (let length = path.length; length > 0; length -= 1) {
    const element = document.getElementById(["plane", ...path.slice(0, length)].join("_"));
    if (element) {
      // A field in a closed part cannot get the focus.
      for (let part = element.closest("details"); part; part = part.parentElement.closest("details")) {
        part.open = true;
      }
      element.scrollIntoView({ block: "center" });
      const control = element.matches("input, select, textarea")
        ? element
        : element.querySelector("input, select, textarea, button, summary");
      control?.focus({ preventScroll: true });
      return true;
    }
  }
  return false;
}

function ErrorList({ errors, onSelect }) {
  return (
    <div className="error-banner" role="alert">
      <strong>The plane has errors</strong>
      <ul className="banner-list">
        {errors.map(({ path, message }) => (
          <li key={`${path?.join(".")} ${message}`}>
            {path?.length > 0 ? (
              <button className="plane-error-link" type="button" onClick={() => onSelect(path)}>
                {pathTitle(path)}
              </button>
            ) : null}{" "}
            {message}
          </li>
        ))}
      </ul>
    </div>
  );
}

// The plane form with its steps, messages and save controls.
export function PlaneEditor({
  dialog,
  setDialog,
  step = "basics",
  onStepChange,
  onClose,
  onSave,
  initialModel = "",
  modelLibraryItems = [],
  hostdHosts = [],
  skillsFactoryItems = [],
  skillsFactoryGroups = [],
  userStorageItems = [],
}) {
  const { mode, planeName, planeState, schemaMissing, serverErrors, warnings, showValidation, state, storedState, templates } = dialog;
  const { schema } = dialog;
  const showForm = Boolean(schema && state);
  const fieldSchema = useMemo(() => schema && formSchema(schema), [schema]);
  const [target, setTarget] = useState(null);
  const serverMessages = useMemo(
    () => serverErrors.map((message) => ({ path: schema && messagePath(message, schema), message })),
    [serverErrors, schema],
  );
  const errors = useMemo(
    () => [...serverMessages, ...(showForm && showValidation ? schemaErrors(state, schema) : [])],
    [serverMessages, showForm, showValidation, state, schema],
  );
  const hints = showForm && showValidation
    ? [
        ...(mode === "new" ? templates[state.plane_mode || "llm"].missing : [])
          .map((pointer) => pointer.split("/").slice(1))
          .filter((path) => valueAt(state, path) === undefined && !errors.some((error) => error.path?.join() === path.join()))
          .map((path) => `${pathTitle(path)} has no value.`),
        ...warnings.map(({ message }) => message),
      ]
    : [];
  const stepsWithErrors = new Set(errors.filter(({ path }) => path?.length > 0).map(({ path }) => stepOfSection(path[0])));

  useEffect(() => {
    // The form shows the fields of a new step after this effect.
    const frame = requestAnimationFrame(() => {
      if (target && focusField(target)) {
        setTarget(null);
      }
    });
    return () => cancelAnimationFrame(frame);
  }, [target, step]);

  // The controller knows how a plane uses a model. An older answer, or an
  // answer after the end of the editor, has no effect.
  const modelRequests = useRef({});
  async function chooseModel(parameter, model, place, field = parameter) {
    const request = {};
    modelRequests.current[field] = request;
    // A save must not go before the answer.
    setDialog((current) => ({ ...current, busy: true }));
    let change;
    try {
      const template = await modelTemplate(parameter, model);
      change = (current) =>
        changePlane(current, (plane) => place(plane, template, current.templates.llm.desired_state_v2));
    } catch (error) {
      change = (current) => ({ ...current, error: error.message || String(error) });
    }
    if (modelRequests.current[field] === request) {
      delete modelRequests.current[field];
      const busy = Object.keys(modelRequests.current).length > 0;
      setDialog((current) => ({ ...change(current), busy }));
    }
  }
  useEffect(() => {
    if (initialModel && showForm) {
      chooseModel("model", initialModel, withPlaneModel);
    }
    return () => {
      modelRequests.current = {};
    };
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [initialModel, showForm]);

  const index = stepIndex(step);
  const title = mode === "new" ? "New plane" : `Edit plane ${planeName}`;
  const editCopy = "Saving stages only the fields that you change. Other stored fields stay as they are.";
  const editorCopy = !showForm
    ? "This plane uses desired state v1. Edit its JSON and stage it in the controller. Runtime changes apply after Start plane."
    : storedState && planeState === "running"
      ? `${editCopy} You can restart the running plane right after save so that the change takes effect.`
      : storedState
        ? `${editCopy} The Advanced step shows the desired state after save.`
        : "Saving stages the desired state in the controller. The Advanced step shows the generated JSON.";
  const saveLabel = mode === "new"
    ? "Create plane"
    : planeState === "running"
      ? "Save changes"
      : "Save staged changes";

  if (schemaMissing) {
    return (
      <section className="panel page-panel plane-editor-page" aria-labelledby="plane-editor-title">
        <h2 id="plane-editor-title">{title}</h2>
        <div className="warning-banner" role="alert">
          This controller does not give the schema of a plane, so the editor has no fields to show. Update the controller, then open the editor again.
        </div>
        <div className="toolbar plane-editor-actions">
          <button className="ghost-button" type="button" onClick={onClose}>Back</button>
        </div>
      </section>
    );
  }

  return (
    <section className="panel page-panel plane-editor-page" aria-labelledby="plane-editor-title">
      <div className="panel-header">
        <div>
          <div className="section-label">Plane editor</div>
          <h2 id="plane-editor-title">{title}</h2>
        </div>
      </div>
      <p className="editor-copy">{editorCopy}</p>
      {showForm ? (
        <nav className="plane-editor-steps" aria-label="Plane editor steps">
          <ol>
            {PLANE_EDITOR_STEPS.map(([key, label, meta], position) => (
              <li key={key}>
                <button
                  type="button"
                  className={`plane-editor-step ${key === step ? "is-active" : ""} ${stepsWithErrors.has(key) ? "has-error" : ""}`}
                  aria-label={stepsWithErrors.has(key) ? `${label}, has errors` : label}
                  aria-current={key === step ? "step" : undefined}
                  onClick={() => onStepChange(key)}
                >
                  <span className="plane-editor-step-number">{position + 1}</span>
                  <span className="plane-editor-step-copy">
                    <span className="plane-editor-step-title">{label}</span>
                    <span className="plane-editor-step-meta">{stepsWithErrors.has(key) ? "Has errors" : meta}</span>
                  </span>
                </button>
              </li>
            ))}
          </ol>
        </nav>
      ) : null}
      {dialog.error ? <div className="error-banner" role="alert">{dialog.error}</div> : null}
      {errors.length > 0 ? (
        <ErrorList
          errors={errors}
          onSelect={(path) => {
            onStepChange(stepOfSection(path[0]));
            setTarget(path);
          }}
        />
      ) : null}
      {hints.length > 0 ? (
        <div className="warning-banner">
          <strong>Hints</strong>
          <ul className="banner-list">
            {hints.map((item) => <li key={item}>{item}</li>)}
          </ul>
        </div>
      ) : null}
      {showForm ? (
        <PlaneForm
          schema={fieldSchema}
          plane={state}
          step={step}
          readonlyName={Boolean(storedState)}
          errors={errors}
          onChange={(change) => setDialog((current) => changePlane(current, change))}
          context={{
            chooseModel,
            hosts: hostdHosts,
            library: modelLibraryItems,
            skills: skillsFactoryItems,
            skillGroups: skillsFactoryGroups,
            users: userStorageItems,
          }}
        />
      ) : null}
      {showForm && step === "advanced" ? (
        <details className="plane-advanced-section plane-generated-json-section">
          <summary className="plane-advanced-summary">Generated JSON</summary>
          <div className="plane-advanced-body">
            <label className="field-label" htmlFor="plane-editor-json">
              {storedState ? "Desired state v2 JSON after save" : "Generated desired state v2 JSON"}
            </label>
            <textarea id="plane-editor-json" className="editor-textarea" value={JSON.stringify(toRequestJson(state), null, 2)} readOnly spellCheck="false" />
          </div>
        </details>
      ) : null}
      {!showForm ? (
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
        {showForm && index > 0 ? (
          <button className="ghost-button" type="button" onClick={() => onStepChange(PLANE_EDITOR_STEPS[index - 1][0])}>
            Back
          </button>
        ) : null}
        {showForm && index < PLANE_EDITOR_STEPS.length - 1 ? (
          <button className="ghost-button" type="button" onClick={() => onStepChange(PLANE_EDITOR_STEPS[index + 1][0])}>
            Next
          </button>
        ) : null}
        <button className="ghost-button primary-action" type="button" onClick={onSave} disabled={dialog.busy}>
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
  const loaded = planeDialog.open && planeDialog.mode === mode && planeDialog.planeName === planeName;

  useEffect(() => {
    loadPlaneEditor(mode, planeName);
    return () => setPlaneDialog(EMPTY_PLANE_DIALOG);
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [mode, planeName]);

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
      initialModel={searchParams.get("model") || ""}
      modelLibraryItems={modelLibrary.items || []}
      hostdHosts={planeNodeOptions}
      skillsFactoryItems={skillsFactory.items || []}
      skillsFactoryGroups={skillsFactory.groups || []}
      userStorageItems={userStorage.items || []}
    />
  );
}
