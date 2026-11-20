import { CHAT_LANGUAGE_OPTIONS } from "../app/constants.js";
import { PlaneV2FormBuilder } from "../planeEditor/PlaneV2FormBuilder.jsx";
import { buildNewPlaneFormState } from "../planeEditor/formState.js";
import { validatePlaneV2Form } from "../planeEditor/validation.js";
import { ActionIcon } from "./ActionIcon.jsx";

export function PlaneEditorDialog({
  dialog,
  setDialog,
  onClose,
  onSave,
  modelLibraryItems,
  hostdHosts,
  peerLinks,
  skillsFactoryItems,
  skillsFactoryGroups = [],
  userStorageItems = [],
}) {
  if (!dialog.open) {
    return null;
  }

  const readOnly = dialog.mode === "view";
  const showFormBuilder = !readOnly && Boolean(dialog.form);
  const showValidation = Boolean(dialog.showValidation);
  const formValidation = showFormBuilder && showValidation
    ? validatePlaneV2Form(dialog.form || buildNewPlaneFormState())
    : { errors: [], warnings: [] };
  const desiredStateLabel = showFormBuilder
    ? "Generated desired state v2 JSON"
    : "Desired state JSON";
  const editorCopy = readOnly
    ? "Read-only desired state JSON for the selected plane."
    : showFormBuilder
      ? dialog.mode === "edit" && dialog.planeState === "running"
        ? "Build or adjust a compact desired-state v2 plane in the form below. Saving updates the controller state first, and the UI can restart the running plane right after save so the new runtime config takes effect."
        : "Build or adjust a compact desired-state v2 plane in the form below. The generated JSON preview is staged in the controller when you save."
      : "Edit desired state JSON and stage it in the controller. Runtime changes are applied only after Start plane.";
  const title =
    dialog.mode === "new"
      ? "New plane"
      : dialog.mode === "edit"
        ? `Edit plane ${dialog.planeName}`
        : `View plane ${dialog.planeName}`;

  return (
    <div className="modal-backdrop" role="presentation" onClick={onClose}>
      <section
        className="modal-card plane-editor-modal"
        role="dialog"
        aria-modal="true"
        aria-labelledby="plane-editor-title"
        onClick={(event) => event.stopPropagation()}
      >
        <div className="panel-header">
          <div>
            <div className="section-label">Plane registry</div>
            <h2 id="plane-editor-title">{title}</h2>
          </div>
          <button
            className="ghost-button compact-button icon-button"
            type="button"
            aria-label="Close dialog"
            title="Close dialog"
            onClick={onClose}
          >
            <ActionIcon kind="close" />
          </button>
        </div>
        <p className="editor-copy">{editorCopy}</p>
        <div className="plane-editor-scroll">
          {dialog.error ? <div className="error-banner">{dialog.error}</div> : null}
          {formValidation.errors.length > 0 ? (
            <div className="error-banner">
              <strong>Form validation</strong>
              <ul className="banner-list">
                {formValidation.errors.map((item) => (
                  <li key={item}>{item}</li>
                ))}
              </ul>
            </div>
          ) : null}
          {formValidation.warnings.length > 0 ? (
            <div className="warning-banner">
              <strong>Warnings</strong>
              <ul className="banner-list">
                {formValidation.warnings.map((item) => (
                  <li key={item}>{item}</li>
                ))}
              </ul>
            </div>
          ) : null}
          {showFormBuilder ? (
            <PlaneV2FormBuilder
              dialog={dialog}
              setDialog={setDialog}
              languageOptions={CHAT_LANGUAGE_OPTIONS}
              modelLibraryItems={modelLibraryItems || []}
              hostdHosts={hostdHosts || []}
              peerLinks={peerLinks || null}
              skillsFactoryItems={skillsFactoryItems || []}
              skillsFactoryGroups={skillsFactoryGroups || []}
              userStorageItems={userStorageItems || []}
              showValidation={showValidation}
            />
          ) : null}
          {showFormBuilder ? (
            <details className="plane-advanced-section plane-generated-json-section">
              <summary className="plane-advanced-summary">Generated JSON</summary>
              <div className="plane-advanced-body">
                <label className="field-label" htmlFor="plane-editor-json">
                  {desiredStateLabel}
                </label>
                <textarea
                  id="plane-editor-json"
                  className="editor-textarea"
                  value={dialog.text}
                  onChange={(event) =>
                    setDialog((current) => ({
                      ...current,
                      text: event.target.value,
                    }))
                  }
                  readOnly
                  spellCheck="false"
                />
              </div>
            </details>
          ) : (
            <>
              <label className="field-label" htmlFor="plane-editor-json">
                {desiredStateLabel}
              </label>
              <textarea
                id="plane-editor-json"
                className="editor-textarea"
                value={dialog.text}
                onChange={(event) =>
                  setDialog((current) => ({
                    ...current,
                    text: event.target.value,
                  }))
                }
                readOnly={readOnly || showFormBuilder}
                spellCheck="false"
              />
            </>
          )}
        </div>
        <div className="toolbar">
          {readOnly ? (
            <button
              className="ghost-button"
              type="button"
              onClick={() =>
                setDialog((current) => ({
                  ...current,
                  mode: "edit",
                  error: "",
                }))
              }
            >
              Edit plane
            </button>
          ) : (
            <>
              <button className="ghost-button" type="button" onClick={onClose} disabled={dialog.busy}>
                Cancel
              </button>
              <button
                className="ghost-button"
                type="button"
                onClick={onSave}
                disabled={dialog.busy || formValidation.errors.length > 0}
              >
                {dialog.mode === "new"
                  ? "Create plane"
                  : dialog.planeState === "running"
                    ? "Save changes"
                    : "Save staged changes"}
              </button>
            </>
          )}
        </div>
      </section>
    </div>
  );
}
