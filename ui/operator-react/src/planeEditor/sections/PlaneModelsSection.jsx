import { FieldHint, ModelLibraryPicker, SectionHeader, updatePlaneDialogForm } from "../controls.jsx";
import { usePlaneForm } from "../PlaneFormContext.jsx";
import {
  applyLibraryModelToPlaneModel,
  assignProfileModel,
  newPlaneModelEntry,
  planeModelFields,
  planeModelNames,
  updatePlaneModelEntry,
} from "../planeModels.js";

const NUMBER_FIELDS = [
  { field: "gpuFraction", label: "GPU fraction", step: "0.05", min: "0.05", max: "1" },
  { field: "memoryCapMb", label: "GPU memory cap, MB", step: "1024", min: "1" },
  { field: "gpuMemoryUtilization", label: "vLLM GPU memory utilization", step: "0.01", min: "0.05", max: "1" },
  { field: "maxModelLen", label: "Max model length", step: "1024", min: "1024" },
];

// Additional models of an LLM plane. Each model runs in its own infer and
// worker containers; interaction profiles select the model of a request.
export function PlaneModelsSection() {
  const { fieldError, form, modelLibraryItems, setDialog } = usePlaneForm();
  if (form.planeMode !== "llm") {
    return null;
  }
  const models = Array.isArray(form.models) ? form.models : [];
  const profiles = form.interactionProfiles || {};
  const modelNames = planeModelNames(form);
  const modelError = fieldError("Model name", "Model \"", "Additional models", "member plane");
  const profileError = fieldError("Profile \"");

  function setModels(update) {
    updatePlaneDialogForm(setDialog, (current) => ({
      ...current,
      models: update(Array.isArray(current.models) ? current.models : []),
    }));
  }
  function updateEntry(index, change) {
    setModels((current) => current.map((entry, position) => (position === index ? change(entry) : entry)));
  }

  return (
    <>
      <SectionHeader
        title="Models"
        description="The primary model is set above. Add more models to run them in this plane on their own containers, for example two instances that share one GPU."
      />
      {models.map((entry, index) => {
        const fields = planeModelFields(entry);
        return (
          <div key={`plane-model-${index}`} className="plane-form-section plane-model-entry">
            <div className="plane-form-grid plane-form-grid-extra-app-heading">
              <label className="field-label">
                <span>Model name</span>
                <input
                  className="text-input"
                  value={fields.name}
                  onChange={(event) =>
                    updateEntry(index, (current) => updatePlaneModelEntry(current, "name", event.target.value))
                  }
                />
              </label>
              <label className="field-label">
                <span>Served model name</span>
                <input
                  className="text-input"
                  value={fields.servedModelName}
                  onChange={(event) =>
                    updateEntry(index, (current) =>
                      updatePlaneModelEntry(current, "servedModelName", event.target.value),
                    )
                  }
                />
              </label>
              <button
                className="ghost-button"
                type="button"
                onClick={() => setModels((current) => current.filter((_, position) => position !== index))}
              >
                Remove
              </button>
            </div>
            <ModelLibraryPicker
              items={modelLibraryItems}
              selectedPath={fields.modelPath}
              onSelect={(item) => updateEntry(index, (current) => applyLibraryModelToPlaneModel(current, item))}
            />
            <div className="plane-form-grid">
              <label className="field-label">
                <span>Node</span>
                <input
                  className="text-input"
                  value={fields.node}
                  onChange={(event) =>
                    updateEntry(index, (current) => updatePlaneModelEntry(current, "node", event.target.value))
                  }
                />
              </label>
              <label className="field-label">
                <span>GPU device</span>
                <input
                  className="text-input"
                  value={fields.gpuDevice}
                  onChange={(event) =>
                    updateEntry(index, (current) => updatePlaneModelEntry(current, "gpuDevice", event.target.value))
                  }
                />
              </label>
              {NUMBER_FIELDS.map(({ field, label, ...limits }) => (
                <label key={field} className="field-label">
                  <span>{label}</span>
                  <input
                    className="text-input"
                    type="number"
                    {...limits}
                    value={fields[field]}
                    onChange={(event) =>
                      updateEntry(index, (current) => updatePlaneModelEntry(current, field, event.target.value))
                    }
                  />
                </label>
              ))}
            </div>
            <p className="plane-form-section-copy">
              Member plane: {form.planeName || "plane"}--{fields.name || "model"}
            </p>
          </div>
        );
      })}
      <div className="plane-form-section-actions">
        <button
          className="ghost-button"
          type="button"
          onClick={() => setModels((current) => [...current, newPlaneModelEntry({ ...form, models: current })])}
        >
          Add model
        </button>
      </div>
      <FieldHint message={modelError} severity="error" />
      {Object.keys(profiles).length > 0 ? (
        <>
          <div className="plane-form-section-header">
            <div className="section-label">Profile models</div>
            <p className="plane-form-section-copy">A request with a profile goes to the model of that profile.</p>
          </div>
          <div className="plane-form-grid">
            {Object.keys(profiles)
              .sort()
              .map((profileName) => (
                <label key={profileName} className="field-label">
                  <span>Profile {profileName}</span>
                  <select
                    className="text-input"
                    value={profiles[profileName]?.model || "primary"}
                    onChange={(event) =>
                      updatePlaneDialogForm(setDialog, (current) => ({
                        ...current,
                        interactionProfiles: assignProfileModel(
                          current.interactionProfiles,
                          profileName,
                          event.target.value,
                        ),
                      }))
                    }
                  >
                    {modelNames.map((name) => (
                      <option key={name} value={name}>
                        {name}
                      </option>
                    ))}
                  </select>
                </label>
              ))}
          </div>
          <FieldHint message={profileError} severity="error" />
        </>
      ) : null}
    </>
  );
}
