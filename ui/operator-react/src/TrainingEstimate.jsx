import React from "react";

const number = value => Number.isFinite(value) ? value.toLocaleString(undefined, { maximumFractionDigits: 3 }) : "Not measured";

export default function TrainingEstimate({ estimate }) {
  if (!estimate) return null;
  return <section aria-label="Training resource estimate" className="wf-final-results">
    <h4>Resource limits before start</h4>
    <p>{estimate.explanation}</p>
    <dl className="training-run-stats">
      <div><dt>GPU-hours at training limits</dt><dd>{number(estimate.gpu_hour_cap)}</dd></div>
      <div><dt>Experiment budget</dt><dd>{number(estimate.budget_hours)} GPU-hours</dd></div>
      <div><dt>Training duration limits</dt><dd>{number(estimate.serial_duration_cap_minutes)} min</dd></div>
      <div><dt>Memory and transfer size</dt><dd>Need profiling</dd></div>
    </dl>
    {estimate.storage && <div className="training-table-wrap"><table><caption>Conservative disk estimate · known inputs counted once per node</caption><thead><tr><th>Node</th><th>Known inputs</th><th>Additional writes</th><th>Coverage</th></tr></thead><tbody>{Object.entries(estimate.storage).filter(([node]) => node).map(([node, value]) => <tr key={node}><th scope="row">{node}</th><td>{number((value.known_input_bytes || 0) / 1024 ** 3)} GiB</td><td>{number((value.write_upper_bound_bytes || 0) / 1024 ** 3)} GiB</td><td>{value.complete ? "Declared upper bound" : "Partial · produced sizes need measurement"}</td></tr>)}</tbody></table></div>}
    {!estimate.budget_covers_all_caps && <p role="status">The experiment budget is below the sum of training limits. It can stop work before the last action. Reduce training limits and leave capacity for GPU checks.</p>}
    <details><summary>Limits for each action</summary><div className="training-table-wrap"><table>
      <caption>Configured limits and executor resource minimums</caption>
      <thead><tr><th>Action</th><th>Node / GPUs</th><th>Completion</th><th>Step limit</th><th>GPU-hour limit</th><th>GPU memory minimum</th></tr></thead>
      <tbody>{estimate.actions.map(action => <tr key={action.block_id}>
        <th scope="row">{action.label}</th><td>{action.node_name || "Controller"}{action.gpu_ids.length ? ` / ${action.gpu_ids.join(", ")}` : " / no GPU"}</td>
        <td>{action.duration_cap_minutes == null ? "Until complete" : `${number(action.duration_cap_minutes)} min training limit`}</td><td>{action.max_steps == null ? "—" : number(action.max_steps)}</td>
        <td>{action.gpu_hour_cap == null ? "Shared experiment budget" : number(action.gpu_hour_cap)}</td><td>{action.resource_minimums.min_gpu_memory_mb == null ? "Not specified" : `${number(action.resource_minimums.min_gpu_memory_mb)} MiB`}</td>
      </tr>)}</tbody>
    </table></div></details>
  </section>;
}
