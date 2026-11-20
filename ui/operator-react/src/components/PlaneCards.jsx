import { useFeedback } from "../app/feedback.jsx";
import { useOperator } from "../app/OperatorContext.jsx";
import { planeDisplayState, planeDisplayStateClass } from "../app/planeView.js";
import { ActionIcon } from "./ActionIcon.jsx";
import { statusDot } from "./common.jsx";

export function PlaneCards({ planeItems }) {
  const {
    actionBusy,
    executePlaneAction,
    openPlaneDashboard,
    openPlaneEditor,
    selectedPlane,
  } = useOperator();
  const { confirm } = useFeedback();
  return (
    <div className="plane-list">
      {planeItems.map((plane) => {
        const selected = plane.name === selectedPlane;
        const displayState = planeDisplayState(plane);
        const displayStateClass = planeDisplayStateClass(plane);
        const planeDeleting = plane.state === "deleting";
        const planeCanRestart = plane.state === "running" && plane.staged_update;
        const planeStartDisabled =
          actionBusy !== "" ||
          planeDeleting ||
          (plane.state === "running" && !planeCanRestart) ||
          plane.state === "starting";
        const planeStopDisabled =
          actionBusy !== "" ||
          planeDeleting ||
          plane.state === "stopped" ||
          plane.state === "stopping";
        const planeModeLabel = plane.plane_mode || "compute";
        return (
          <article
            key={plane.name}
            className={`plane-card ${selected ? "is-selected" : ""}`}
          >
            <button
              className="plane-card-main"
              type="button"
              aria-label={`plane ${plane.name} ${displayState} generation ${plane.generation ?? "n/a"}`}
              onClick={() => openPlaneDashboard(plane.name)}
            >
              <div className="plane-card-top">
                <div className="plane-name">{plane.name}</div>
                <div className={`pill ${displayStateClass}`}>
                  {statusDot(displayStateClass)}
                  <span>{displayState}</span>
                </div>
              </div>
              <div className="plane-card-meta">
                <span>{planeModeLabel}</span>
                <span>gen {plane.generation ?? "n/a"}</span>
                <span>applied {plane.applied_generation ?? 0}</span>
                <span>{plane.instance_count ?? 0} instances</span>
                <span>{plane.node_count ?? 0} nodes</span>
                {plane.failed_assignments ? (
                  <span>{plane.failed_assignments} failed assignments</span>
                ) : null}
              </div>
            </button>
            <div className="plane-card-actions">
              <button
                className="ghost-button compact-button plane-action-button"
                type="button"
                disabled={planeStartDisabled}
                onClick={() => executePlaneAction(planeCanRestart ? "restart" : "start", plane.name)}
              >
                {planeCanRestart ? "Restart" : "Start"}
              </button>
              <button
                className="ghost-button compact-button plane-action-button"
                type="button"
                disabled={planeStopDisabled}
                onClick={() => executePlaneAction("stop", plane.name)}
              >
                Stop
              </button>
              <button
                className="ghost-button compact-button icon-button"
                type="button"
                aria-label={`View plane ${plane.name}`}
                title={`View plane ${plane.name}`}
                onClick={() => openPlaneDashboard(plane.name)}
              >
                <ActionIcon kind="view" />
              </button>
              <button
                className="ghost-button compact-button icon-button"
                type="button"
                aria-label={`Edit plane ${plane.name}`}
                title={`Edit plane ${plane.name}`}
                onClick={() => openPlaneEditor("edit", plane.name)}
              >
                <ActionIcon kind="edit" />
              </button>
              <button
                className="ghost-button compact-button icon-button"
                type="button"
                aria-label={`Change model or engine of plane ${plane.name}`}
                title={`Change model or engine of plane ${plane.name}`}
                onClick={() => openPlaneEditor("edit", plane.name, "model")}
              >
                <ActionIcon kind="models" />
              </button>
              <button
                className="ghost-button compact-button danger-button icon-button"
                type="button"
                disabled={actionBusy !== ""}
                aria-label={`Delete plane ${plane.name}`}
                title={`Delete plane ${plane.name}`}
                onClick={async () => {
                  const confirmed = await confirm({
                    title: `Delete plane ${plane.name}`,
                    message: "NAIM stops the plane, removes its infer and worker runtime, and then removes it from the controller registry.",
                    confirmLabel: "Delete plane",
                    danger: true,
                  });
                  if (confirmed) {
                    await executePlaneAction("delete", plane.name);
                  }
                }}
              >
                <ActionIcon kind="delete" />
              </button>
            </div>
          </article>
        );
      })}
    </div>
  );
}
