import { fetchJson, trainingPath } from "../app/api.js";
import { useOperator } from "../app/OperatorContext.jsx";
import { hostObservationItemsFromPayload } from "../telemetryHostObservations.js";
import TrainingWorkspace from "../TrainingWorkspace.jsx";

export function TrainingPage() {
  const {
    authState,
    globalHostObservations,
    hostObservations,
    modelLibrary,
    planeNodeOptions,
    refreshTrainingJobs,
    setTrainingView,
    trainingJobs,
  } = useOperator();
  const role = authState.user?.role;
  return (
    <section className="panel page-panel models-page-panel" aria-labelledby="training-title">
      <div className="panel-header">
        <div>
          <div className="section-label">Training</div>
          <h2 id="training-title">Training</h2>
        </div>
      </div>
      <div className="page-copy">
        Build training workflows, follow runs and review their results. Executors, credentials and budgets are
        in Settings › Training.
      </div>
      <TrainingWorkspace
        canManage={["admin", "training_operator"].includes(role)}
        canRegister={role === "admin"}
        userId={authState.user?.id}
        jobs={trainingJobs}
        nodes={planeNodeOptions}
        models={modelLibrary.items}
        observations={hostObservationItemsFromPayload(globalHostObservations || hostObservations)}
        fetchJson={fetchJson}
        path={trainingPath}
        refreshJobs={refreshTrainingJobs}
        onViewChange={setTrainingView}
      />
    </section>
  );
}
