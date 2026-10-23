import React, { useEffect, useId, useRef, useState } from "react";
import { publicPath } from "./publicPath.js";

const number = value => new Intl.NumberFormat(undefined, { maximumFractionDigits: 4 }).format(value || 0);
const send = body => ({ method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(body) });
const date = new Intl.DateTimeFormat(undefined, { year:"numeric", month:"short", day:"numeric", hour:"2-digit", minute:"2-digit", second:"2-digit", hourCycle:"h23" });

function BudgetRecords({ budget, fetchJson, path }) {
  const [open, setOpen] = useState(false); const [error, setError] = useState("");
  const [records, setRecords] = useState(null); const [reload, setReload] = useState(0);
  useEffect(() => {
    if (!open) return;
    let active = true; setError("");
    Promise.all([fetchJson(path(`budgets/${budget.id}/leases`)), fetchJson(path(`budgets/${budget.id}/history`))])
      .then(([leases, changes]) => { if (active) setRecords({ leases:leases.leases || [], changes:changes.changes || [] }); })
      .catch(error => { if (active) setError(error.message); });
    return () => { active = false; };
  }, [open, budget.id, budget.used_hours, budget.reserved_hours, budget.limit_hours, budget.confirmation_pending_count, fetchJson, path, reload]);
  return <details onToggle={event => setOpen(event.currentTarget.open)}>
    <summary>Allocations and limit changes</summary>
    {error && <p role="alert">{error} <button type="button" className="ghost-button" onClick={() => setReload(value => value + 1)}>Reload records</button></p>}
    {open && !records && !error && <p role="status">Loading budget records…</p>}
    {records && <>
      <div className="training-table-wrap" tabIndex={0} role="region" aria-label="GPU allocation records"><table><caption>GPU allocations across related runs</caption><thead><tr><th scope="col">Run / action</th><th scope="col">Node</th><th scope="col">State</th><th scope="col">Used · GPU-h</th><th scope="col">Reserved · GPU-h</th></tr></thead>
        <tbody>{records.leases.map(lease => {
          const used = lease.state === "settled" ? lease.charged_gpu_ms : lease.observed_gpu_ms;
          const reserved = ["queued", "active"].includes(lease.state) ? Math.max(0, lease.maximum_gpu_ms - used) : 0;
          return <tr key={lease.id}><th scope="row" className="wf-path"><a href={`${publicPath("/")}?page=models&tab=training&run=${encodeURIComponent(lease.run_id)}`}>{lease.run_name || lease.run_id}</a><br />{lease.job_name || lease.job_id}</th><td>{lease.node_name}</td><td>{lease.confirmation_required ? "Release unconfirmed" : lease.state}</td><td>{number(used / 3600000)}</td><td>{number(reserved / 3600000)}</td></tr>;
        })}</tbody></table></div>
      {!records.leases.length && <p className="list-detail">No GPU allocations are recorded.</p>}
      <div className="training-table-wrap" tabIndex={0} role="region" aria-label="Limit change records"><table><caption>Budget limit changes</caption><thead><tr><th scope="col">Time</th><th scope="col">User</th><th scope="col">Change</th><th scope="col">Previous · GPU-h</th><th scope="col">New limit · GPU-h</th></tr></thead><tbody>{records.changes.map(change => <tr key={change.id}><th scope="row">{date.format(new Date(change.at_ms))}</th><td>{change.actor_username}</td><td>{change.event}</td><td>{number(change.previous_hours)}</td><td>{number(change.limit_hours)}</td></tr>)}</tbody></table></div>
    </>}
  </details>;
}

export function TrainingBudgetSelector({ fetchJson, path, value = "", onChange, disabled, Help, owner = "", onBusy }) {
  const id = useId();
  const [budgets, setBudgets] = useState([]);
  const [error, setError] = useState("");
  const [loading, setLoading] = useState(true);
  const [busy, setBusy] = useState(false);
  const [name, setName] = useState("");
  const [limit, setLimit] = useState("");
  const [createOpen, setCreateOpen] = useState(false);
  const [reload, setReload] = useState(0);
  const nameInput = useRef(null);
  useEffect(() => {
    let active = true;
    setLoading(true); setError("");
    fetchJson(path("budgets")).then(result => { if (active) setBudgets(result.budgets || []); })
      .catch(error => { if (active) setError(error.message); })
      .finally(() => { if (active) setLoading(false); });
    return () => { active = false; };
  }, [fetchJson, path, reload]);
  const selected = budgets.find(budget => budget.id === value);
  async function create() {
    setError("");
    if (!name.trim()) { setError("Enter a shared budget name."); nameInput.current?.focus(); return; }
    if (limit === "" || !Number.isFinite(Number(limit)) || Number(limit) < 0) {
      setError("Enter a GPU-hour limit of zero or more."); return;
    }
    setBusy(true); onBusy?.(true);
    try {
      const result = await fetchJson(path("budgets"), send({ name: name.trim(), limit_hours: Number(limit), ...(owner ? { owner_username: owner } : {}) }));
      setBudgets(items => [result.budget, ...items]); onChange(result.budget.id); setName(""); setLimit(""); setCreateOpen(false);
    } catch (error) { setError(error.message); }
    finally { setBusy(false); onBusy?.(false); }
  }
  return <div className="wf-field wf-shared-budget">
    <div className="wf-field-title"><label htmlFor={`${id}-select`}>Experiment budget</label><Help label="Experiment budget">Share one GPU allowance across several runs. Every attempt and check uses this allowance. A run also keeps its own limit. Leave this on “New budget for this run” for a separate experiment.</Help></div>
    <select id={`${id}-select`} className="text-input" disabled={disabled || busy || loading} value={value} onChange={event => onChange(event.target.value)}>
      <option value="">New budget for this run</option>
      {value && !selected && <option value={value}>Selected budget · {value}</option>}
      {budgets.map(budget => <option key={budget.id} value={budget.id}>{budget.name} · {number(budget.remaining_hours)} GPU-h available</option>)}
    </select>
    {loading && <p role="status" className="list-detail">Loading experiment budgets…</p>}
    {selected && <p className="list-detail">{number(selected.used_hours)} used · {number(selected.reserved_hours)} reserved · {number(selected.limit_hours)} GPU-h limit</p>}
    {error && <div role="alert" className="list-detail">{error} <button type="button" className="ghost-button" disabled={busy || loading} onClick={() => setReload(value => value + 1)}>Reload budgets</button></div>}
    <details className="wf-budget-create" open={createOpen} onToggle={event => setCreateOpen(event.currentTarget.open)}><summary>Create a shared budget</summary>
      <p className="list-detail">Create it once, then select it in each related run. Budget owner: {owner || "your account"}.</p>
      <div className="wf-field"><label htmlFor={`${id}-name`}>Shared budget name</label><input ref={nameInput} className="text-input" id={`${id}-name`} maxLength={200} disabled={disabled || busy || !createOpen} value={name} onChange={event => setName(event.target.value)} /></div>
      <div className="wf-field"><div className="wf-field-title"><label htmlFor={`${id}-limit`}>Shared limit · GPU-hours</label><Help label="Shared limit">The total GPU time for all runs that use this budget. One hour on two GPUs uses two GPU-hours. File transfer and result publication use no GPU time.</Help></div><input className="text-input" id={`${id}-limit`} type="number" min="0" max="1000000" step="any" disabled={disabled || busy || !createOpen} value={limit} onChange={event => setLimit(event.target.value)} /></div>
      <button type="button" className="ghost-button" disabled={disabled || busy} onClick={create}>{busy ? "Creating budget…" : "Create and select budget"}</button>
    </details>
  </div>;
}

export function TrainingBudgetSummary({ budget, fetchJson, path, canManage, onChanged, Help }) {
  const id = useId(); const [limit, setLimit] = useState("");
  const [busy, setBusy] = useState(false); const [error, setError] = useState("");
  useEffect(() => { setLimit(budget?.limit_hours ?? ""); setError(""); }, [budget?.id, budget?.limit_hours]);
  if (!budget) return null;
  async function increase(event) {
    event.preventDefault(); setError(""); setBusy(true);
    try {
      const response = await fetchJson(path(`budgets/${encodeURIComponent(budget.id)}`), { ...send({ limit_hours: Number(limit) }), method: "PUT" });
      onChanged(response.budget);
    } catch (error) { setError(error.message); }
    finally { setBusy(false); }
  }
  return <section className="wf-budget-summary" aria-label="Shared experiment budget">
    <div className="wf-field-title"><h4>{budget.name}</h4><Help label="Shared experiment budget">These values include every run that uses this budget. Used time includes live GPU allocations and final receipts. Reserved time is held for pending or active work. Checks can reserve the unspent balance and return unused time when they finish. Reserved time has not been spent. A lost connection does not return an active reservation.</Help></div>
    <dl className="training-run-stats"><div><dt>Used · GPU-h</dt><dd>{number(budget.used_hours)}</dd></div><div><dt>Reserved · GPU-h</dt><dd>{number(budget.reserved_hours)}</dd></div><div><dt>Unspent · GPU-h</dt><dd>{number(Math.max(0, budget.limit_hours - budget.used_hours))}</dd></div><div><dt>Available to reserve · GPU-h</dt><dd>{number(budget.remaining_hours)}</dd></div><div><dt>Shared limit · GPU-h</dt><dd>{number(budget.limit_hours)}</dd></div></dl>
    {budget.limit_exceeded && <p role="alert">Confirmed allocation exceeds this limit. New GPU work cannot start. Review the allocation receipts.</p>}
    {budget.confirmation_pending_count > 0 && <p role="status">GPU allocations that await worker confirmation of release: {budget.confirmation_pending_count}. Their reservations remain held.</p>}
    {canManage && <details><summary>Increase the shared limit</summary><p className="list-detail">This allows more GPU time across all related runs. It does not change a run’s own limit.</p>
      <form onSubmit={increase} className="wf-budget-increase"><div className="wf-field"><label htmlFor={`${id}-limit`}>New shared limit · GPU-hours</label><input className="text-input" id={`${id}-limit`} type="number" min={budget.limit_hours} max="1000000" step="any" required disabled={busy} value={limit} onChange={event => setLimit(event.target.value)} /></div><button type="submit" className="ghost-button" disabled={busy}>{busy ? "Saving limit…" : "Save shared limit"}</button></form>
      {error && <p role="alert">{error}</p>}
    </details>}
    {canManage && <BudgetRecords budget={budget} fetchJson={fetchJson} path={path} />}
  </section>;
}
