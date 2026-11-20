import { startTransition } from "react";
import { useOperator } from "../app/OperatorContext.jsx";
import { planeDisplayState, planeDisplayStateClass } from "../app/planeView.js";
import { ActionIcon } from "./ActionIcon.jsx";
import { statusDot } from "./common.jsx";

export function PlaneCards({ planeItems, deleteTargetPage = "planes" }) {
  const {
    actionBusy,
    executePlaneAction,
    openPlaneDashboard,
    openPlaneDialog,
    selectedPlane,
    setSelectedPage,
    setSelectedPlane,
  } = useOperator();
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
                onClick={() => openPlaneDialog("edit", plane.name)}
              >
                <ActionIcon kind="edit" />
              </button>
              <button
                className="ghost-button compact-button danger-button icon-button"
                type="button"
                disabled={actionBusy !== ""}
                aria-label={`Delete plane ${plane.name}`}
                title={`Delete plane ${plane.name}`}
                onClick={async () => {
                  const confirmed = window.confirm(
                    `Delete plane ${plane.name}? This will stop it, remove related infer and worker runtime, and then remove it from the controller registry.`,
                  );
                  if (!confirmed) {
                    return;
                  }
                  startTransition(() => {
                    setSelectedPlane(plane.name);
                    setSelectedPage(deleteTargetPage);
                  });
                  await executePlaneAction("delete", plane.name);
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

export function PlaneListPanel({
    sectionLabel,
    title,
    copy,
    planeItems,
    deleteTargetPage = "planes",
    showCreateButton = false,
    emptyContent = null,
  }) {
  const {
    openPlaneDialog,
  } = useOperator();
  return (
    <section className="panel page-panel">
      <div className="panel-header">
        <div>
          <div className="section-label">{sectionLabel}</div>
          <h2>{title}</h2>
        </div>
        {showCreateButton ? (
          <button
            className="ghost-button"
            type="button"
            onClick={() => openPlaneDialog("new")}
          >
            New plane
          </button>
        ) : null}
      </div>
      {copy ? <div className="page-copy">{copy}</div> : null}
      {planeItems.length === 0
        ? emptyContent
        : <PlaneCards planeItems={planeItems} deleteTargetPage={deleteTargetPage} />}
    </section>
  );
}
