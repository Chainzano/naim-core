import React from "react";
import { ModelAcceptance } from "./ModelAcceptance.jsx";
import TrainingModelReport from "./TrainingModelReport.jsx";

export function workflowOutputsWithResults(run) {
  return (run.stages || []).flatMap(stage => {
    if (stage.result?.format === "naim-model-report-v1")
      return [{ id:`${stage.key}:report`, stage, value:stage.result, label:stage.label || "Model report" }];
    const type = run.graph?.nodes?.find(node => node.id === stage.key)?.type;
    const operation = (run.executors || []).flatMap(executor => executor.operations.map(operation => ({ ...operation, type:`runtime.${executor.id}.${operation.id}` }))).find(operation => operation.type === type);
    return Object.entries(stage.result?.outputs || {}).map(([key, value]) => ({
      id:`${stage.key}:${key}`, stage, value, operation,
      label:operation?.outputs?.find(port => port.key === key)?.label || key.replaceAll("_", " "),
    }));
  });
}

export default function TrainingArtifactResults({ outputs }) {
  const artifacts = outputs.filter(({ value }) => value.sha256 && value.kind !== "report");
  const checks = outputs.filter(({ value }) => ["accepted", "experimental"].includes(value.status) && value.kind === "report");
  const measurements = outputs.flatMap(output => Object.entries(output.value.evaluation || {}).filter(([, value]) => Number.isFinite(value)).map(([key, value]) => ({ ...output, key, measured:value,
    metric:output.operation?.metrics?.find(metric => metric.key === key),
  })));
  return <>
    {outputs.filter(({ value }) => value.format === "naim-model-report-v1").map(({ id, value }) => <TrainingModelReport key={id} report={value} />)}
    {artifacts.length > 0 && <section aria-label="Saved outputs"><h5>Saved outputs</h5>{artifacts.map(({ id, stage, value, label }) => <article className="list-card" key={id}>
      <strong>{stage.label || stage.key} · {label}</strong>
      <p className="list-detail">{value.kind} · {value.format || "Unspecified format"}</p>
      <dl className="training-run-stats">
        <div><dt>Storage</dt><dd>{value.storage_publication?.node_name || value.node_name || "Not reported"} · {value.storage_publication?.status || "Not published"}</dd></div>
        {Number.isFinite(value.file_count) && <div><dt>Files</dt><dd>{value.file_count.toLocaleString()}</dd></div>}
        {Number.isFinite(value.size_bytes) && <div><dt>Size</dt><dd>{(value.size_bytes / 1048576).toLocaleString(undefined, { maximumFractionDigits:1 })} MiB</dd></div>}
        {Object.entries(value.splits || {}).filter(([, count]) => Number.isFinite(count)).map(([name, count]) => <div key={name}><dt>{name} records</dt><dd>{count.toLocaleString()}</dd></div>)}
      </dl>
      <details><summary>Version details</summary><p className="wf-path">SHA-256: {value.sha256}</p>{value.path && <p className="wf-path">Location: {value.path}</p>}</details>
    </article>)}</section>}
    {checks.map(({ id, stage, value, label }) => <article className="list-card" key={id}><strong>{stage.label || stage.key} · {label}</strong><ModelAcceptance acceptance={value} /></article>)}
    {measurements.length > 0 && <div className="training-table-wrap"><table><caption>Measured executor results</caption><thead><tr><th>Action</th><th>Report</th><th>Split</th><th>Measure</th><th>Value</th><th>Node</th></tr></thead><tbody>{measurements.map(({ id, stage, value, label, key, measured, metric }) => <tr key={`${id}:${key}`}>
      <th scope="row">{stage.label || stage.key}</th><td>{label}</td><td>{value.split || "—"}</td><td>{metric?.label || key.replaceAll("_", " ")}</td><td>{measured.toLocaleString(undefined, { maximumSignificantDigits:6 })}{metric?.unit ? ` ${metric.unit}` : ""}</td><td>{stage.job?.node_name || stage.controller_check?.node_name || value.node_name || "—"}</td>
    </tr>)}</tbody></table></div>}
  </>;
}
