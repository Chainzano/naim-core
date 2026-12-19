import { FieldHint, InfoLabel, ModelLibraryPicker } from "./controls.jsx";
import {
  assignProfileModel,
  newPlaneModelEntry,
  planeModelFields,
  planeModelNames,
  updatePlaneModelEntry,
  withAdditionalModel,
} from "./planeModels.js";
import { fieldErrors, pathTitle } from "./planeSchema.js";

const HEADING_FIELDS = [
  { field: "name", label: "Model name", path: "name" },
  { field: "servedModelName", label: "Served model name", path: "model_served_model_name" },
];
const FIELDS = [
  { field: "node", label: "Node", path: "placement_execution_node" },
  { field: "gpuDevice", label: "GPU device", path: "worker_gpu_device" },
  { field: "gpuFraction", label: "GPU fraction", path: "resources_worker_gpu_fraction", step: "0.05" },
  { field: "memoryCapMb", label: "GPU memory cap, MB", path: "resources_worker_memory_cap_mb", step: "1024" },
  { field: "gpuMemoryUtilization", label: "vLLM GPU memory utilization", path: "runtime_gpu_memory_utilization", step: "0.01" },
  { field: "maxModelLen", label: "Max model length", path: "runtime_max_model_len", step: "1024" },
];

// Additional models of an LLM plane. Each model runs in its own infer and
// worker containers; interaction profiles select the model of a request. The
// form shows the usual fields of an entry. Its other fields stay.
export function PlaneModels({ schema, formData = [], errorSchema, rawErrors = [], fieldPathId, onChange, registry }) {
  const { chooseModel, library, plane, update } = registry.formContext;
  const profiles = plane.interaction?.profiles || {};
  const modelNames = planeModelNames(plane);
  const change = (models) => onChange(models, fieldPathId.path);
  const changeEntry = (index, next) => change(formData.map((entry, position) => (position === index ? next : entry)));

  return (
    <section className="plane-section" id={fieldPathId.$id} aria-labelledby={`${fieldPathId.$id}-title`}>
      <div className="plane-section-heading">
        <h3 id={`${fieldPathId.$id}-title`}>{schema.title}</h3>
      </div>
      <p className="plane-form-section-copy">
        {schema.description} Each model runs in its own containers, for example two instances that share one GPU.
      </p>
      {formData.map((entry, index) => {
        const values = planeModelFields(entry);
        const errors = fieldErrors(errorSchema?.[index]);
        const id = `${fieldPathId.$id}_${index}`;
        const input = ({ field, label, path, step }) => {
          const invalid = errors.some((error) => error.path.join("_") === path);
          return (
            <label key={field} className="field-label">
              <span>{label}</span>
              <input
                id={`${id}_${path}`}
                className={invalid ? "text-input is-invalid" : "text-input"}
                type={step ? "number" : "text"}
                step={step}
                value={values[field]}
                aria-invalid={invalid || undefined}
                aria-describedby={invalid ? `${id}__error` : undefined}
                onChange={(event) => changeEntry(index, updatePlaneModelEntry(entry, field, event.target.value))}
              />
            </label>
          );
        };
        return (
          <div key={`plane-model-${index}`} id={id} className="plane-group plane-model-entry">
            <div className="plane-form-grid plane-form-grid-extra-app-heading">
              {HEADING_FIELDS.map(input)}
              <button className="ghost-button" type="button" onClick={() => change(formData.filter((_, position) => position !== index))}>
                Remove
              </button>
            </div>
            <ModelLibraryPicker
              items={library}
              selectedPath={values.modelPath}
              onSelect={(item) => chooseModel("additional_model", item.path, (current, template) => ({
                ...current,
                models: (current.models || []).map((model, position) =>
                  (position === index ? withAdditionalModel(model, template) : model)),
              }), id)}
            />
            <div className="plane-form-grid">
              {FIELDS.map(input)}
            </div>
            <p className="plane-form-section-copy">
              Member plane: {plane.plane_name || "plane"}--{values.name || "model"}
            </p>
            <div id={`${id}__error`}>
              {errors.map(({ path, message }) => (
                <FieldHint key={`${path} ${message}`} message={`${pathTitle(path)}: ${message}`} />
              ))}
            </div>
          </div>
        );
      })}
      {rawErrors.map((message) => <FieldHint key={message} message={message} />)}
      <div className="plane-form-section-actions">
        <button className="ghost-button" type="button" onClick={() => change([...formData, newPlaneModelEntry(plane)])}>
          Add model
        </button>
      </div>
      {Object.keys(profiles).length > 0 ? (
        <>
          <InfoLabel info="A request with a profile goes to the model of that profile.">Profile models</InfoLabel>
          <div className="plane-form-grid">
            {Object.keys(profiles).sort().map((name) => (
              <label key={name} className="field-label">
                <span>Profile {name}</span>
                <select
                  className="text-input"
                  value={profiles[name]?.model || "primary"}
                  onChange={(event) => update((current) => ({
                    ...current,
                    interaction: {
                      ...current.interaction,
                      profiles: assignProfileModel(current.interaction.profiles, name, event.target.value),
                    },
                  }))}
                >
                  {modelNames.map((model) => <option key={model} value={model}>{model}</option>)}
                </select>
              </label>
            ))}
          </div>
        </>
      ) : null}
    </section>
  );
}
