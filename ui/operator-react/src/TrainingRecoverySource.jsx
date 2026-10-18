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
