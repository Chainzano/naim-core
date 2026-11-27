import { planeKnowledgeVaultPath } from "../../app/api.js";
import { useOperator } from "../../app/OperatorContext.jsx";
import { EmptyState, SummaryCard } from "../../components/common.jsx";
import { DeferredKnowledgeGraph } from "../../components/DeferredKnowledgeGraph.jsx";
import { summarizeKnowledgeGraph } from "../../knowledgeVault.js";

export function PlaneKnowledgeTab() {
  const {
    knowledgeContextPolicy,
    knowledgeEnabled,
    planeKnowledge,
    refreshPlaneKnowledge,
    selectedKnowledgeIds,
    selectedPlane,
    setPlaneKnowledge,
  } = useOperator();
  const graphSummary = summarizeKnowledgeGraph(planeKnowledge.graph);
  return (
    <div className="dashboard-plane-detail-scroll">
      <div className="summary-grid">
        <SummaryCard
          label="Knowledge"
          value={knowledgeEnabled ? "enabled" : "disabled"}
          meta={`${selectedKnowledgeIds.length} selected`}
        />
        <SummaryCard
          label="Graph nodes"
          value={graphSummary.nodeCount}
          meta={`${graphSummary.edgeCount} relations`}
        />
        <SummaryCard
          label="Context budget"
          value={knowledgeContextPolicy.token_budget ?? "default"}
          meta={`graph ${knowledgeContextPolicy.include_graph === false ? "off" : "on"} / depth ${knowledgeContextPolicy.max_graph_depth ?? 1}`}
        />
      </div>

      {planeKnowledge.error ? <div className="error-banner">{planeKnowledge.error}</div> : null}
      {!knowledgeEnabled ? (
        <EmptyState
          title="Knowledge Base disabled"
          detail="Enable Knowledge Base in the plane editor to attach canonical records to interaction context."
        />
      ) : null}

      <div className="panel-grid plane-knowledge-grid">
        <section className="subpanel">
          <div className="subpanel-header">
            <h3>Selected records</h3>
            <span className="subpanel-meta">{selectedKnowledgeIds.length} id(s)</span>
          </div>
          <div className="toolbar">
            <button
              className="ghost-button"
              type="button"
              onClick={refreshPlaneKnowledge}
              disabled={planeKnowledge.busy}
            >
              Refresh knowledge
            </button>
          </div>
          <div className="list-column">
            {selectedKnowledgeIds.length === 0 ? (
              <EmptyState
                title="No selected records"
                detail="The graph falls back to plane-scoped search results."
              />
            ) : (
              selectedKnowledgeIds.map((knowledgeId) => (
                <article className="list-card" key={knowledgeId}>
                  <div className="factory-skill-table-id">{knowledgeId}</div>
                </article>
              ))
            )}
          </div>
        </section>

        <section className="subpanel">
          <div className="subpanel-header">
            <h3>Plane Knowledge Graph</h3>
            <span className="subpanel-meta">
              {planeKnowledge.busy ? "loading" : `${graphSummary.nodeCount} node(s)`}
            </span>
          </div>
          <div className="knowledge-vault-graph-panel">
            <DeferredKnowledgeGraph graph={planeKnowledge.graph} loading={planeKnowledge.busy} variant="overview" apiBase={planeKnowledgeVaultPath(selectedPlane, "").replace(/\/$/, "")} />
          </div>
        </section>

        <section className="subpanel">
          <div className="subpanel-header">
            <h3>Search results</h3>
            <span className="subpanel-meta">{planeKnowledge.results.length} item(s)</span>
          </div>
          <div className="list-column">
            {planeKnowledge.results.length === 0 ? (
              <EmptyState title="No plane knowledge records" />
            ) : (
              planeKnowledge.results.slice(0, 12).map((item) => (
                <article className="list-card" key={`${item.knowledge_id || item.id}:${item.block_id || ""}`}>
                  <div className="card-row">
                    <strong>{item.title || item.knowledge_id || item.block_id}</strong>
                    <span className="tag">{item.type || "knowledge"}</span>
                  </div>
                  <div className="list-detail">
                    <div className="factory-skill-table-id">{item.knowledge_id || item.id || item.block_id}</div>
                    <div>{item.summary || "No summary"}</div>
                  </div>
                </article>
              ))
            )}
          </div>
        </section>
      </div>
    </div>
  );
}
