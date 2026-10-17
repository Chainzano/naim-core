import React from "react";

export function ModelAcceptance({ acceptance, status }) {
  const state = acceptance?.status || status;
  if (!state) return null;
  const accepted = state === "accepted";
  return <div className="model-acceptance">
    <span className={`status-badge ${accepted ? "status-connected" : "status-warning"}`}>
      {accepted ? "Accepted model" : "Experimental model"}
    </span>
    {!accepted ? <p className="list-detail">Saved for review. Excluded from automatic model selection.</p> : null}
    {acceptance?.reasons?.length ? <details><summary>Acceptance details</summary><ul>
      {acceptance.reasons.map((reason, index) => <li key={index}>{reason}</li>)}
    </ul></details> : null}
  </div>;
}
