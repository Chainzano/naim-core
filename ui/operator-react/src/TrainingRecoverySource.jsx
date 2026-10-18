import React from "react";

export function recoverySourceKey(source) {
  return source ? `${source.mode}:${source.version}` : "graph";
}

export default function TrainingRecoverySource({ id, options = [], selected, disabled, onChange, Help }) {
  const unavailable = options.filter(option => !option.compatible);
  function label(option) {
    return `${option.mode === "full_state" ? `Step ${option.step}` : "Saved model"} · Attempt ${option.attempt}`;
  }
  return <section className="wf-recovery-source" aria-label="Recovery source">
    <div className="wf-field"><div className="wf-field-title"><label htmlFor={id}>Start this attempt from</label><Help label="Recovery source">Complete training state restores the saved weights, optimizer, random state, data position and training settings. Model weights start new optimization. Graph inputs repeat the inputs and settings in this plan. Earlier attempts and their GPU cost remain recorded.</Help></div>
      <select id={id} className="text-input" value={recoverySourceKey(selected)} disabled={disabled}
        onChange={event => onChange(options.find(option => recoverySourceKey(option) === event.target.value) || null)}>
        <option value="graph">Graph inputs</option>
        {[["full_state", "Complete training state"], ["weights_only", "New optimization from model weights"]].map(([mode, title]) => {
          const choices = options.filter(option => option.mode === mode);
          return choices.length > 0 && <optgroup label={title} key={mode}>{choices.map(option => <option key={option.version}
            value={recoverySourceKey(option)} disabled={!option.compatible} title={option.reason || title}>{label(option)}</option>)}</optgroup>;
        })}
      </select>
    </div>
    <p className="list-detail" role="status">{selected?.mode === "full_state"
      ? `Continue after step ${selected.step}. Saved training settings are locked. Keep ${selected.gpu_count} GPU${selected.gpu_count === 1 ? "" : "s"} and a compatible runtime.`
      : selected?.mode === "weights_only" ? "Keep the saved model weights. Start with a new optimizer, random state and step count."
      : "Repeat the plan's inputs. A previous attempt is not resumed automatically."}</p>
    {!options.length && <p className="list-detail">No saved output has been verified for recovery. You can repeat the graph inputs.</p>}
    {unavailable.length > 0 && <details><summary>Why some saved outputs are unavailable</summary><ul>{unavailable.map(option =>
      <li key={recoverySourceKey(option)}>{label(option)}: {option.reason}</li>)}</ul></details>}
  </section>;
}

export function TrainingAttemptSource({ selection, pending = false, ports = [] }) {
  if (!selection) return null;
  const inputs = Object.entries(selection.inputs || {}).filter(([key]) => key !== selection.input_key).flatMap(([key, value]) =>
    (Array.isArray(value) ? value : [value]).filter(item => item?.sha256).map((item, index) => ({
      key: `${key}:${index}`, label: `${ports.find(port => port.key === key)?.label || key.replaceAll("_", " ")}${Array.isArray(value) ? ` ${index + 1}` : ""}`, version: item.sha256,
    })));
  return <section className="wf-attempt-source" aria-label="Attempt starting point">
    <h5>{pending ? "Next attempt source" : "Attempt source"}</h5>
    <p className="list-detail">{selection.mode === "full_state"
      ? `Complete training state · Step ${selection.step}` : "Model weights · new optimization"}</p>
    <details><summary>Verified source versions</summary><p className="wf-path">{selection.version}</p>{inputs.length > 0 && <ul>{inputs.map(input => <li key={input.key}>{input.label}<p className="wf-path">{input.version}</p></li>)}</ul>}</details>
  </section>;
}


export function TrainingExecutorVersion({id,options=[],selected="",disabled,onChange,Help}) {
  if (!options.length) return null;
  const original=options.find(option=>option.original);
  const active=selected ? options.find(option=>option.sha256===selected) : original;
  return <section className="wf-recovery-source" aria-label="Attempt executor">
    <div className="wf-field"><div className="wf-field-title"><label htmlFor={id}>Executor for this attempt</label>
      <Help label="Attempt executor">Keep the recorded executor, or select an administrator-registered update for this action. The update must keep its input, output and CUDA contract. Complete training state keeps its original executor. Earlier attempts and other actions keep their recorded versions. Changing the selection resets pending parameter edits.</Help></div>
      <select id={id} className="text-input" value={selected || original?.sha256 || ""} disabled={disabled}
        onChange={event=>onChange(event.target.value===original?.sha256?"":event.target.value)}>
        {selected && !active && <option value={selected} disabled>Registered update changed · select again</option>}
        {options.map(option=><option key={option.sha256} value={option.sha256} disabled={!option.compatible} title={option.reason || ""}>
          {option.original?"Recorded executor":"Registered update"} · {option.version}
        </option>)}
      </select>
    </div>
    {selected && !active && <p role="alert" className="training-error">The registered executor changed. Select its current version or the recorded executor.</p>}
    {active && <details><summary>Executor image</summary><p className="wf-path">{active.image}</p><p className="wf-path">{active.sha256}</p></details>}
    {options.some(option=>!option.compatible) && <p className="list-detail">Some updates change this action's contract. Create a new plan to use them.</p>}
  </section>;
}
