import React from "react";
import { workflowBlockKinds, workflowDataTypes, workflowFieldType, workflowTypeColor } from "./trainingWorkflowTypes.js";

const statusPaths = {
  completed: "m5 12 4 4L19 6", failed: "m6 6 12 12M6 18 18 6",
  running: "m9 5 10 7-10 7z", stopped: "M8 5v14M16 5v14", stopping: "M8 5v14M16 5v14",
  awaiting_budget: "M12 8v5l3 2M21 12a9 9 0 1 1-18 0 9 9 0 0 1 18 0",
  skipped: "m5 5 9 7-9 7zM19 5v14", awaiting_review: "M12 5v8M12 18v1",
};

export function WorkflowStatus({ status = "draft" }) {
  return <span className={`wf-status wf-status-${status}`}>
    <svg viewBox="0 0 24 24" width="14" height="14" fill="none" stroke="currentColor" strokeWidth="2" strokeLinecap="round" strokeLinejoin="round" aria-hidden="true">
      {statusPaths[status] ? <path d={statusPaths[status]} /> : <circle cx="12" cy="12" r="7" />}
    </svg>{status.replaceAll("_", " ")}
  </span>;
}

export function WorkflowType({ type, label, symbol, className = "" }) {
  const item = workflowDataTypes[type] || workflowDataTypes.artifact;
  return <span className={`wf-type ${className}`} data-type={type} title={workflowDataTypes[type]?.description || label || item.description} style={{ "--wf-type-color": workflowTypeColor(type) }}>
    <span aria-hidden="true">{symbol || item.symbol}</span>{label || item.label}
  </span>;
}

export function WorkflowFieldType({ field }) {
  const { tone, label } = workflowFieldType(field);
  return <WorkflowType type={tone} label={label} className="wf-field-type" />;
}

export function WorkflowLegend() {
  return <details className="wf-legend">
    <summary>Graph legend</summary>
    <p>Block headers show the action type. Indicators show its state. Ports and lines show the data type. Dotted dependency lines mean “wait for this action”.</p>
    <div className="wf-legend-grid">
      <section aria-label="Block types"><h4>Block types</h4><ul>{Object.entries(workflowBlockKinds).map(([key, item]) => <li key={key}>
        <WorkflowType type={item.tone} label={item.label} symbol={item.symbol} />
      </li>)}</ul></section>
      <section aria-label="Connection types"><h4>Ports and connections</h4><ul>{Object.entries(workflowDataTypes).map(([key, item]) => <li key={key} className="wf-legend-connection">
        <svg width="32" height="12" viewBox="0 0 32 12" aria-hidden="true"><path d="M0 6h32" stroke={workflowTypeColor(key)} strokeWidth="2" strokeDasharray={item.pattern} /></svg>
        <WorkflowType type={key} />
        <span className="wf-legend-description">{item.description}</span>
      </li>)}</ul></section>
      <section aria-label="Block states"><h4>States</h4><ul>{["pending", "queued", "running", "completed", "stopped", "failed", "skipped", "awaiting_review", "awaiting_budget"].map(status => <li key={status}><WorkflowStatus status={status} /></li>)}</ul></section>
    </div>
  </details>;
}
