import { useCallback, useEffect, useMemo, useState } from "react";
import { fetchJson, planePath } from "../../app/api.js";
import { workOrderBase, workOrderChanges, workOrderProblems } from "../../campusActions.js";

const MAX_ROLE_AGENTS = 16;
const LIMITS = { maxAgents: [1, 32], maxActiveWorkers: [1, 16] };

// The work order of the blueprint: the office part of the desired state of
// the plane and the order that the operator edits. It loads when the
// blueprint opens.
export function useWorkOrder(planeName, officeRoles, open) {
  const [state, setState] = useState({ desired: null, loading: false, error: "" });
  const [order, setOrder] = useState(null);
  const load = useCallback(async () => {
    setState((current) => ({ ...current, loading: true, error: "" }));
    try {
      const plane = await fetchJson(planePath(planeName));
      const desired = plane?.desired_state_v2?.office || {};
      // The order starts from the new state, which can have changes of another person.
      setOrder(null);
      setState({ desired, loading: false, error: "" });
    } catch (failure) {
      setState((current) => ({ ...current, loading: false, error: failure?.message || "The desired state is not available." }));
    }
  }, [planeName]);
  useEffect(() => {
    if (open) load();
  }, [open, load]);
  // The base follows the roles of the office; the order starts as the base.
  const base = useMemo(() => (state.desired ? workOrderBase(state.desired, officeRoles) : null), [state.desired, officeRoles]);
  useEffect(() => {
    setOrder((current) => (base && (!current || current.plane !== planeName) ? { ...base, plane: planeName } : current));
  }, [base, planeName]);
  useEffect(() => {
    if (!open) setOrder(null);
  }, [open]);
  const reset = () => base && setOrder({ ...base, plane: planeName });
  return { base, order, setOrder, reset, reload: load, loading: state.loading, error: state.error };
}

function Stepper({ id, value, min, max, onChange, label }) {
  return (
    <input
      id={id}
      type="number"
      min={min}
      max={max}
      value={value}
      aria-label={label}
      onChange={(event) => {
        const next = Number(event.target.value);
        if (Number.isInteger(next)) onChange(Math.min(max, Math.max(min, next)));
      }}
    />
  );
}

// The work order panel under the building in blueprint mode. Nothing
// changes before the operator signs it; the controller checks the order and
// saves it in the desired state.
export function WorkOrderPanel({ planeName, workOrder, diff, onClose }) {
  const [busy, setBusy] = useState(false);
  const [message, setMessage] = useState({ text: "", error: false });
  const { base, order, setOrder } = workOrder;
  if (workOrder.error) {
    return <section className="pb-work-order panel" aria-label="Work order"><p className="pb-work-error" role="alert">{workOrder.error}</p></section>;
  }
  if (!order || !base) {
    return <section className="pb-work-order panel" aria-label="Work order"><p role="status">Loading the work order…</p></section>;
  }
  const problems = workOrderProblems(order);
  const changes = workOrderChanges(base, order);
  const changed = Object.keys(changes).length > 0;
  const setRole = (name, value) => setOrder({ ...order, agents: { ...order.agents, [name]: value } });
  const sign = async () => {
    setBusy(true);
    setMessage({ text: "", error: false });
    try {
      const saved = await fetchJson(`${planePath(planeName)}/office-workorder`, {
        method: "PUT",
        body: JSON.stringify(changes),
      });
      const start = saved.restart_required ? "after the next restart of the plane" : "when the plane starts";
      const text = saved.changed ? `The work order is signed. The office uses it ${start}.` : "The plane has this work order already.";
      setMessage({ text, error: false });
      await workOrder.reload();
    } catch (failure) {
      setMessage({ text: failure?.message || "The controller refused the work order.", error: true });
    } finally {
      setBusy(false);
    }
  };
  return (
    <section className="pb-work-order panel" aria-labelledby="pb-work-order-title">
      <div className="pb-work-head">
        <h3 id="pb-work-order-title">Work order · blueprint of {planeName}</h3>
        <button type="button" className="ghost-button" onClick={onClose}>Close the blueprint</button>
      </div>
      <p className="pb-work-note">Nothing changes before you sign the work order. In the building, outlines are new agents and dashed desks are agents that leave. The office uses a signed order after the next restart of the plane.</p>
      <table className="pb-work-table">
        <thead>
          <tr><th scope="col">Role</th><th scope="col">Now</th><th scope="col">Agents</th><th scope="col">Change</th></tr>
        </thead>
        <tbody>
          {Object.keys(order.agents).map((name) => {
            const change = diff[name];
            const id = `pb-role-${name}`;
            return (
              <tr key={name}>
                <th scope="row"><label htmlFor={id}>{name}</label></th>
                <td>{change ? change.now : "—"}</td>
                <td>
                  <select id={id} value={order.agents[name]} onChange={(event) => setRole(name, Number(event.target.value))}>
                    <option value={0}>auto</option>
                    {Array.from({ length: MAX_ROLE_AGENTS }, (_, index) => index + 1).map((value) => <option key={value} value={value}>{value}</option>)}
                  </select>
                </td>
                <td>
                  {change?.added ? <span className="pb-change is-added">+{change.added} new</span> : null}
                  {change?.removed ? <span className="pb-change is-removed">−{change.removed} leave</span> : null}
                  {!change ? <span className="pb-change">starts agents when tasks wait</span> : null}
                  {change && !change.added && !change.removed ? <span className="pb-change">no change</span> : null}
                </td>
              </tr>
            );
          })}
        </tbody>
      </table>
      <div className="pb-work-limits">
        <label htmlFor="pb-max-agents">Agent limit</label>
        <Stepper id="pb-max-agents" label="Agent limit" value={order.maxAgents} min={LIMITS.maxAgents[0]} max={LIMITS.maxAgents[1]} onChange={(value) => setOrder({ ...order, maxAgents: value })} />
        <label htmlFor="pb-max-workers">Worker limit</label>
        <Stepper id="pb-max-workers" label="Worker limit" value={order.maxActiveWorkers} min={LIMITS.maxActiveWorkers[0]} max={LIMITS.maxActiveWorkers[1]} onChange={(value) => setOrder({ ...order, maxActiveWorkers: value })} />
      </div>
      {problems.length ? <ul className="pb-work-problems" role="alert">{problems.map((problem) => <li key={problem}>{problem}</li>)}</ul> : null}
      {message.text ? <p className={message.error ? "pb-work-error" : "pb-work-done"} role={message.error ? "alert" : "status"}>{message.text}</p> : null}
      <div className="pb-work-actions">
        <button type="button" className="primary-button" disabled={busy || !changed || problems.length > 0} onClick={sign}>
          {busy ? "Signing…" : "Sign the work order"}
        </button>
        <button type="button" className="ghost-button" disabled={busy || !changed} onClick={workOrder.reset}>Reset</button>
      </div>
    </section>
  );
}
