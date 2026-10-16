import { useState } from "react";

export function parseTrainingValues(text, type) {
  if (!text.trim()) return type === "source_weights" ? {} : [];
  const parts = text.split(",").map(value => value.trim());
  if (parts.some(value => !value)) throw new Error("Remove empty entries between commas.");
  if (type === "source_weights") {
    const entries = parts.map(part => {
      const pair = part.split("=").map(value => value.trim());
      if (pair.length !== 2 || !pair[0] || !pair[1]) throw new Error("Use source=weight, for example libri=0.5, ami=0.1.");
      const weight = Number(pair[1]);
      if (!Number.isFinite(weight) || weight < 0) throw new Error("Use finite weights of zero or more.");
      return [pair[0], weight];
    });
    if (new Set(entries.map(([key]) => key)).size !== entries.length) throw new Error("Use each source name once.");
    if (!entries.some(([, value]) => value > 0)) throw new Error("At least one source needs a positive weight.");
    return Object.fromEntries(entries);
  }
  const values = type === "number_list" ? parts.map(Number) : parts;
  if (type === "number_list" && values.some(value => !Number.isFinite(value) || Math.abs(value) > 10)) throw new Error("Use finite numbers from −10 to 10.");
  if (new Set(values).size !== values.length) throw new Error("Use each value once.");
  return values;
}

export function TrainingValues({ id, value, type, disabled, onChange, onValidityChange, retainedText, onDraftChange }) {
  const formatted = type === "source_weights" ? Object.entries(value || {}).map(([key, number]) => `${key}=${number}`).join(", ") : (value || []).join(", ");
  const [draft, setDraft] = useState(retainedText ?? null);
  const [error, setError] = useState("");
  function commit() {
    if (draft === null) return;
    try { onChange(parseTrainingValues(draft, type)); onValidityChange(true); onDraftChange(null); setDraft(null); setError(""); }
    catch (reason) { onValidityChange(false); setError(reason.message); }
  }
  return <>
    <input id={id} className="text-input" value={draft ?? formatted} disabled={disabled}
      aria-invalid={Boolean(error)} aria-describedby={error ? `${id}-error` : undefined}
      onChange={event => {
        const text = event.target.value; onDraftChange(text); setDraft(text); setError("");
        try { parseTrainingValues(text, type); onValidityChange(true); }
        catch { onValidityChange(false); }
      }} onBlur={commit}
      onKeyDown={event => { if (event.key === "Enter") { event.preventDefault(); commit(); } }} />
    {error && <p id={`${id}-error`} role="alert">{error}</p>}
  </>;
}
