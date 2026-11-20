import React from "react";

export const KnowledgeGraph = React.lazy(() =>
  import("../KnowledgeGraph.jsx").then((module) => ({
    default: module.KnowledgeGraph,
  })),
);

export function DeferredKnowledgeGraph(props) {
  return (
    <React.Suspense
      fallback={
        <div className="empty-state" role="status">
          Loading Knowledge Vault graph…
        </div>
      }
    >
      <KnowledgeGraph {...props} />
    </React.Suspense>
  );
}
