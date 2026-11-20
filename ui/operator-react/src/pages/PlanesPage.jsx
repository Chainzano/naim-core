import { useOperator } from "../app/OperatorContext.jsx";
import { OnboardingCard } from "../components/common.jsx";
import { PlaneListPanel } from "../components/PlaneCards.jsx";

export function PlanesPage() {
  const {
    openPlaneDialog,
    planes,
  } = useOperator();
  return <PlaneListPanel {...{
      sectionLabel: "Planes",
      title: "Plane registry",
      copy:
        "Select a plane to inspect it on Dashboard, or manage its lifecycle directly from the editor and action controls.",
      planeItems: planes,
      deleteTargetPage: "planes",
      showCreateButton: true,
      emptyContent: <OnboardingCard onCreatePlane={() => openPlaneDialog("new")} />,
    }} />;
}
