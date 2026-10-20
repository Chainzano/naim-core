import React, { useEffect, useMemo, useState } from "react";
import { TrainingBudgetSelector } from "./TrainingBudget.jsx";
import { withResources } from "./trainingParameterResources.js";
import ExecutorParameters from "./ExecutorParameters.jsx";
import { parameterDefaults } from "./trainingParameterState.js";


export default function TrainingPlanGenerator({ fetchJson, path, nodes, resources, observations = [], Help, onCreated }) {
  const instanceId = React.useId().replaceAll(":", "");
  const fieldId = key => `${instanceId}-${key}`;
  const [plans, setPlans] = useState([]); const [selected, setSelected] = useState("");
  const [loading, setLoading] = useState(true);
  const [values, setValues] = useState({}); const [name, setName] = useState("");
  const [experimentBudget, setExperimentBudget] = useState("");
  const [budgetBusy, setBudgetBusy] = useState(false);
  const [hours, setHours] = useState(2); const [budgetEdited, setBudgetEdited] = useState(false); const [storage, setStorage] = useState("");
  const [busy, setBusy] = useState(false); const [error, setError] = useState("");
  useEffect(() => {
    let active = true; setLoading(true);
    fetchJson(path("plans")).then(result => { if (active) {
      const next = result.plans?.find(plan => plan.available !== false) || result.plans?.[0];
      setPlans(result.plans || []); setSelected(next?.id || ""); setValues(next ? parameterDefaults(next.parameters) : {});
    } })
      .catch(error => { if (active) setError(error.message); })
      .finally(() => { if (active) setLoading(false); });
    return () => { active = false; };
  }, [fetchJson, path]);
  const plan = plans.find(plan => plan.id === selected);
  const planGroups = useMemo(() => {
    const groups = new Map();
    for (const item of plans) {
      const id = item.id.split(".")[0];
      if (!groups.has(id)) groups.set(id, { id, label:item.executor_label || id, plans:[] });
      groups.get(id).plans.push(item);
    }
    return [...groups.values()];
  }, [plans]);
  useEffect(() => { if (plan && !budgetEdited) setHours(plan.budget_hint_hours ?? 2); }, [plan, budgetEdited]);
  const schema = useMemo(() => withResources(plan?.parameters, nodes, resources, values, observations), [plan, nodes, resources, values, observations]);
  async function generate(event) {
    event.preventDefault(); setBusy(true); setError("");
    try {
      const result = await fetchJson(path(`plans/${encodeURIComponent(selected)}`), {
        method:"POST", headers:{ "Content-Type":"application/json" },
        body:JSON.stringify({ output_name:name.trim(), gpu_budget_hours:Number(hours), storage_node:storage, experiment_budget_id:experimentBudget, parameters:values }),
      });
      onCreated(result.draft);
    } catch (error) { setError(error.message); } finally { setBusy(false); }
  }
  return <section className="wf-plan-generator" aria-label="Generate training plan">
    <h4>Generate an editable plan</h4><p>Choose a workflow template. Set its inputs and limits, then review every action before starting.</p>
    {error && <p role="alert">{error}</p>}
    {loading ? <p className="list-detail" role="status">Loading workflow templates…</p> : !plans.length ? (!error && <p className="list-detail">No plan templates are registered. An administrator can install an executor manifest with complete plans.</p>) :
      <form onSubmit={generate}>
        <div className="wf-field"><label htmlFor={fieldId("wf-plan-method")}>Workflow template</label><select className="text-input" id={fieldId("wf-plan-method")} disabled={busy} value={selected} onChange={event => { const next = plans.find(plan => plan.id === event.target.value); setSelected(event.target.value); setValues(next ? parameterDefaults(next.parameters) : {}); }}>{planGroups.map(group => <optgroup key={group.id} label={group.label}>{group.plans.map(plan => <option key={plan.id} value={plan.id} disabled={plan.available === false}>{plan.label}{plan.available === false ? " · missing executor" : ""}</option>)}</optgroup>)}</select><p className="list-detail">{plan?.description}</p>{plan?.available === false && <p role="status">Install the required executor operations before creating this plan: {plan.missing_operations?.join(", ")}</p>}</div>
        <div className="wf-settings-grid">
          <div className="wf-field"><div className="wf-field-title"><label htmlFor={fieldId("wf-plan-name")}>Experiment name</label><Help label="Experiment name">A name that helps you find this experiment and its final model.</Help></div><input className="text-input" id={fieldId("wf-plan-name")} required maxLength={200} disabled={busy} value={name} onChange={event => setName(event.target.value)} /></div>
          <div className="wf-field"><div className="wf-field-title"><label htmlFor={fieldId("wf-plan-budget")}>Run GPU-hours</label><Help label="Run GPU-hours">The allowance for this run, including all attempts and checks. Two GPUs for one hour use two GPU-hours. File-only plans use zero. The generated draft does not start computation.</Help></div><input className="text-input" id={fieldId("wf-plan-budget")} type="number" min="0" step="any" required disabled={busy} value={hours} onChange={event => { setHours(event.target.value); setBudgetEdited(true); }} /></div>
          <div className="wf-field"><div className="wf-field-title"><label htmlFor={fieldId("wf-plan-storage")}>Output storage</label><Help label="Output storage">Keep the dataset versions, model packages and test reports on this registered storage node.</Help></div><select className="text-input" id={fieldId("wf-plan-storage")} required disabled={busy} value={storage} onChange={event => setStorage(event.target.value)}><option value="">Select storage</option>{resources.storage_nodes?.map(node => <option key={node.node_name} value={node.node_name}>{node.node_name}</option>)}</select></div>
        </div>
        <TrainingBudgetSelector fetchJson={fetchJson} path={path} value={experimentBudget} onChange={setExperimentBudget} disabled={busy} Help={Help} onBusy={setBudgetBusy} />
        {schema && <ExecutorParameters id={`${instanceId}-wf-plan-${selected}`} schema={schema} value={values} onChange={setValues} disabled={busy} Help={Help}
          formContext={{ fetchJson, path, storageNode:values.storage }}
          uiSchema={{ ...(values.dataset_source_type === "storage" ? { dataset_source:{ "ui:widget":"TrainingStorageSource" } } : {}),
            ...(values.source_type === "storage" && schema.properties?.source ? { source:{ "ui:widget":"TrainingStorageSource" } } : {}) }} />}
        <button className="primary-button" type="submit" disabled={busy || budgetBusy || plan?.available === false}>{busy ? "Generating…" : "Create editable plan"}</button>
      </form>}
  </section>;
}
