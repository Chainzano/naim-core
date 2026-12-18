import { useCallback, useEffect, useState } from "react";
import { fetchJson, trainingPath } from "../../app/api.js";
import { useOperator } from "../../app/OperatorContext.jsx";
import { TrainingBudgetSummary } from "../../TrainingBudget.jsx";
import TrainingExecutors from "../../TrainingExecutors.jsx";
import { FieldHelp } from "../../TrainingWorkflow.jsx";

function SharedBudgets({ canManage }) {
  const [budgets, setBudgets] = useState([]);
  const [error, setError] = useState("");
  const [loading, setLoading] = useState(true);
  const load = useCallback(async () => {
    setError("");
    try {
      setBudgets((await fetchJson(trainingPath("budgets"))).budgets || []);
    } catch (reason) {
      setError(reason.message);
    } finally {
      setLoading(false);
    }
  }, []);
  useEffect(() => {
    load();
  }, [load]);
  if (loading) {
    return <p role="status" className="list-detail">Loading shared budgets…</p>;
  }
  return (
    <>
      {error ? <p role="alert" className="training-error">{error}</p> : null}
      {budgets.length === 0 && !error ? (
        <p className="list-detail">No shared budgets. Create one when you set the budget of a training run.</p>
      ) : null}
      {budgets.map((budget) => (
        <TrainingBudgetSummary key={budget.id} budget={budget} fetchJson={fetchJson} path={trainingPath}
          canManage={canManage} onChanged={load} Help={FieldHelp} />
      ))}
    </>
  );
}

// Executors, runtime image, credentials, controller links and shared budgets.
export default function TrainingSettings() {
  const { authState } = useOperator();
  const role = authState.user?.role;
  const canManage = ["admin", "training_operator"].includes(role);
  return (
    <div className="dashboard-stack">
      <section className="subpanel" aria-labelledby="training-executors-title">
        <div className="subpanel-header">
          <h3 id="training-executors-title">Executors and access</h3>
          <span className="subpanel-meta">Runtime image, source credentials, controller links and executors</span>
        </div>
        <TrainingExecutors fetchJson={fetchJson} path={trainingPath} canManage={canManage} canRegister={role === "admin"} Help={FieldHelp} onRegistered={async () => {}} />
      </section>
      <section className="subpanel" aria-labelledby="training-budgets-title">
        <div className="subpanel-header">
          <h3 id="training-budgets-title">Shared budgets</h3>
          <span className="subpanel-meta">GPU-hour limits that several runs share</span>
        </div>
        <SharedBudgets canManage={canManage} />
      </section>
    </div>
  );
}
