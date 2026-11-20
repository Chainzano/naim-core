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
    resolvePlaneEnrichment,
    selectedKnowledgeIds,
    selectedPlane,
    setPlaneKnowledge,
  } = useOperator();
  const graphSummary = summarizeKnowledgeGraph(planeKnowledge.graph);
  const resolverSelectedSkills = Array.isArray(planeKnowledge.resolverResult?.selected_skills)
    ? planeKnowledge.resolverResult.selected_skills
    : [];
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

        <section className="subpanel">
          <div className="subpanel-header">
            <h3>Enrichment resolver</h3>
            <span className="subpanel-meta">Plane-owned SkillsFactory replica</span>
          </div>
          <textarea
            className="editor-textarea plane-form-textarea"
            value={planeKnowledge.resolverPrompt}
            onChange={(event) =>
              setPlaneKnowledge((current) => ({
                ...current,
                resolverPrompt: event.target.value,
              }))
            }
            placeholder="Type a prompt to see which plane skills would be selected"
          />
          <div className="toolbar">
            <button
              className="ghost-button"
              type="button"
              disabled={planeKnowledge.resolverBusy || !planeKnowledge.resolverPrompt.trim()}
              onClick={resolvePlaneEnrichment}
            >
              Resolve enrichment
            </button>
          </div>
          {planeKnowledge.resolverError ? (
            <div className="error-banner">{planeKnowledge.resolverError}</div>
          ) : null}
          {planeKnowledge.resolverResult ? (
            <div className="list-card">
              <div className="metric-grid compact-metric-grid">
                <div className="metric-row"><span>Mode</span><strong>{planeKnowledge.resolverResult.skill_resolution_mode || "none"}</strong></div>
                <div className="metric-row"><span>Candidates</span><strong>{planeKnowledge.resolverResult.candidate_count ?? 0}</strong></div>
                <div className="metric-row"><span>Selected</span><strong>{resolverSelectedSkills.length}</strong></div>
              </div>
              <div className="list-column">
                {resolverSelectedSkills.length === 0 ? (
                  <EmptyState title="No skills matched" detail="This prompt should not trigger Skills enrichment." />
                ) : (
                  resolverSelectedSkills.map((skill) => (
                    <article className="list-card" key={skill.id}>
                      <div className="card-row">
                        <strong>{skill.name || skill.id}</strong>
                        <span className="tag">{skill.score ?? 0}</span>
                      </div>
                      <div className="list-detail">
                        <div className="factory-skill-table-id">{skill.id}</div>
                        <div>{skill.rationale || "No rationale"}</div>
                      </div>
                    </article>
                  ))
                )}
              </div>
            </div>
          ) : null}
        </section>
      </div>
    </div>
  );
}
