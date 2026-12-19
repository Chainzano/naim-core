import { useOperator } from "../app/OperatorContext.jsx";
import { OnboardingCard } from "../components/common.jsx";
import { PlaneCards } from "../components/PlaneCards.jsx";

export function PlanesPage() {
  const { openPlaneEditor, pageError, planes } = useOperator();
  return (
    <section className="panel page-panel">
      <div className="panel-header">
        <div>
          <div className="section-label">Planes</div>
          <h2>Plane registry</h2>
        </div>
        <button className="ghost-button" type="button" onClick={() => openPlaneEditor("new")}>
          New plane
        </button>
      </div>
      <div className="page-copy">
        Open a plane to see its live status, or edit, start, stop and delete it from its card.
      </div>
      {pageError ? <div className="error-banner" role="alert">{pageError}</div> : null}
      {planes.length === 0 ? (
        <OnboardingCard onCreatePlane={() => openPlaneEditor("new")} />
      ) : (
        <PlaneCards planeItems={planes} />
      )}
    </section>
  );
}
