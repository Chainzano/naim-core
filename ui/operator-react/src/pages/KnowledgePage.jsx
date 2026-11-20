import { useOperator } from "../app/OperatorContext.jsx";
import { EmptyState, statusDot } from "../components/common.jsx";
import { HostServiceControls } from "../components/HostCards.jsx";
import { DeferredKnowledgeGraph } from "../components/DeferredKnowledgeGraph.jsx";

export function KnowledgePage() {
  const {
    knowledgeGraphSummary,
    knowledgeVaultGraph,
    knowledgeVaultGraphBusy,
    knowledgeVaultGraphError,
    knowledgeVaultNavClass,
    knowledgeVaultStatus,
    knowledgeVaultStatusText,
    refreshKnowledgeVaultGraph,
    dashboardHostItems,
    isStorageRoleEligible,
    isStorageRoleSelected,
  } = useOperator();
  const storageHosts = dashboardHostItems.filter(
    (host) => host?.node_name && (isStorageRoleSelected(host) || isStorageRoleEligible(host)),
  );
  return (
    <section className="panel page-panel knowledge-vault-page-panel">
      <div className="panel-header">
        <div>
          <div className="section-label">Knowledge Vault</div>
          <h2>Canonical Knowledge Vault</h2>
        </div>
        <div className="toolbar">
          <span className={`tag ${knowledgeVaultNavClass}`}>
            {statusDot(knowledgeVaultNavClass)}
            <span>{knowledgeVaultStatusText}</span>
          </span>
          <button
            className="ghost-button"
            type="button"
            onClick={refreshKnowledgeVaultGraph}
            disabled={knowledgeVaultGraphBusy}
          >
            Refresh
          </button>
        </div>
      </div>

      {knowledgeVaultGraphError ? (
        <div className="error-banner">{knowledgeVaultGraphError}</div>
      ) : null}

      <div className="knowledge-vault-overview-grid">
        <article className="summary-card">
          <span>Loaded records</span>
          <strong>{knowledgeGraphSummary.nodeCount}</strong>
        </article>
        <article className="summary-card">
          <span>Loaded relations</span>
          <strong>{knowledgeGraphSummary.edgeCount}</strong>
          <small>{knowledgeGraphSummary.canonicalEdgeCount} canonical · {knowledgeGraphSummary.indexEdgeCount} index links</small>
          <small>Link index: {knowledgeGraphSummary.indexState}</small>
        </article>
        <article className="summary-card">
          <span>Service</span>
          <strong>{knowledgeVaultStatusText}</strong>
        </article>
        <article className="summary-card">
          <span>Node</span>
          <strong>{knowledgeVaultStatus?.node_name || "unassigned"}</strong>
        </article>
      </div>

      <div className="knowledge-vault-graph-panel">
        <DeferredKnowledgeGraph graph={knowledgeVaultGraph} loading={knowledgeVaultGraphBusy} variant="overview" />
      </div>

      <section className="subpanel knowledge-service-panel" aria-labelledby="knowledge-service-title">
        <div className="subpanel-header">
          <h3 id="knowledge-service-title">Service placement</h3>
          <span className="subpanel-meta">Knowledge Vault runs as a service container on one storage node</span>
        </div>
        {storageHosts.length === 0 ? (
          <EmptyState title="No storage nodes" detail="No node reports a usable storage root yet." />
        ) : (
          <ul className="knowledge-service-list">
            {storageHosts.map((host) => (
              <li key={host.node_name}>
                <strong>{host.node_name}</strong>
                <HostServiceControls host={host} />
              </li>
            ))}
          </ul>
        )}
      </section>
    </section>
  );
}
