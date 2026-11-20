import { NavLink } from "react-router";
import { useOperator } from "../app/OperatorContext.jsx";
import { peerLinkState } from "../app/nodesView.js";
import { pagePath } from "../app/routes.js";
import { EmptyState, statusDot } from "../components/common.jsx";
import { HostCards, HostOverviewModal } from "../components/HostCards.jsx";

function NodesTabs() {
  return (
    <nav className="page-tabs" aria-label="Nodes sections">
      <NavLink end className="tab-link" to={pagePath("nodes")}>Nodes</NavLink>
      <NavLink className="tab-link" to={`${pagePath("nodes")}/diagnostics`}>Diagnostics</NavLink>
    </nav>
  );
}

function NodesDiagnostics() {
  const {
    peerLinkDiagnostics,
    peerLinkDiagnosticsSummary,
    peerLinkItems,
    peerLinkSummary,
    telemetryBrowserLatency,
  } = useOperator();
  return (
    <div className="dashboard-stack">
      <section className="subpanel" aria-labelledby="telemetry-latency-title">
        <div className="subpanel-header">
          <h3 id="telemetry-latency-title">Telemetry stream latency</h3>
          <span className="subpanel-meta">Time this browser needs to receive and apply node telemetry</span>
        </div>
        <div className="telemetry-latency-strip">
          <span>Receive <strong>{Math.round(telemetryBrowserLatency.receiveDelayMs || 0)} ms</strong></span>
          <span>Parse <strong>{Number(telemetryBrowserLatency.parseMs || 0).toFixed(1)} ms</strong></span>
          <span>Reduce <strong>{Number(telemetryBrowserLatency.reduceMs || 0).toFixed(1)} ms</strong></span>
          <span>Apply <strong>{Number(telemetryBrowserLatency.applyMs || 0).toFixed(1)} ms</strong></span>
        </div>
      </section>
      <section className="subpanel dashboard-services-panel">
        <div className="subpanel-header">
          <h3>LAN peer links</h3>
          <span className="subpanel-meta">
            {`${peerLinkSummary.direct || 0} direct / ${peerLinkSummary.partial || 0} partial / ${peerLinkSummary.stale || 0} stale`}
          </span>
        </div>
        {peerLinkItems.length === 0 ? (
          <EmptyState
            title="No LAN peers"
            detail="Waiting for hostd peer discovery telemetry."
          />
        ) : (
          <div className="plane-list">
            {peerLinkItems.slice(0, 8).map((link) => (
              <article
                className="node-card"
                key={`${link?.observer_node_name}:${link?.peer_node_name}`}
              >
                <div className="card-row">
                  <strong>{link?.observer_node_name || "node"} to {link?.peer_node_name || "peer"}</strong>
                  <div className={`pill ${link?.state === "direct" ? "is-healthy" : link?.state === "partial" ? "is-warning" : "is-muted"}`}>
                    {statusDot(link?.state === "direct" ? "is-healthy" : link?.state === "partial" ? "is-warning" : "is-muted")}
                    <span>{link?.state || "unknown"}</span>
                  </div>
                </div>
                <div className="metric-grid">
                  <div className="metric-row"><span>Endpoint</span><strong>{link?.peer_endpoint || "n/a"}</strong></div>
                  <div className="metric-row"><span>Remote</span><strong>{link?.remote_address || "n/a"}</strong></div>
                  <div className="metric-row"><span>Interface</span><strong>{link?.local_interface || "n/a"}</strong></div>
                  <div className="metric-row"><span>RTT</span><strong>{link?.rtt_ms ? `${link.rtt_ms} ms` : "n/a"}</strong></div>
                </div>
              </article>
            ))}
          </div>
        )}
      </section>
      {peerLinkDiagnostics.length > 0 ? (
        <section className="subpanel dashboard-services-panel">
          <div className="subpanel-header">
            <h3>LAN diagnostics</h3>
            <span className="subpanel-meta">
              {`${peerLinkDiagnosticsSummary.unregistered || 0} unregistered`}
            </span>
          </div>
          <div className="plane-list">
            {peerLinkDiagnostics.slice(0, 8).map((link) => (
              <article
                className="node-card"
                key={`diagnostic:${link?.observer_node_name}:${link?.peer_node_name}`}
              >
                <div className="card-row">
                  <strong>{link?.observer_node_name || "node"} to {link?.peer_node_name || "peer"}</strong>
                  <div className="pill is-warning">
                    {statusDot("is-warning")}
                    <span>{link?.diagnostic_reason || "unregistered"}</span>
                  </div>
                </div>
                <div className="metric-grid">
                  <div className="metric-row"><span>Endpoint</span><strong>{link?.peer_endpoint || "n/a"}</strong></div>
                  <div className="metric-row"><span>Remote</span><strong>{link?.remote_address || "n/a"}</strong></div>
                  <div className="metric-row"><span>Interface</span><strong>{link?.local_interface || "n/a"}</strong></div>
                  <div className="metric-row"><span>State</span><strong>{link?.state || peerLinkState(link)}</strong></div>
                </div>
              </article>
            ))}
          </div>
        </section>
      ) : null}
    </div>
  );
}

export function NodesPage({ tab = "nodes" }) {
  const { dashboardHostItems, selectedHostOverview } = useOperator();
  return (
    <section className="panel page-panel" aria-labelledby="nodes-title">
      <div className="panel-header">
        <div>
          <div className="section-label">Nodes</div>
          <h2 id="nodes-title">{tab === "diagnostics" ? "Node diagnostics" : "Naim nodes"}</h2>
        </div>
      </div>
      <NodesTabs />
      {tab === "diagnostics" ? (
        <NodesDiagnostics />
      ) : (
        <>
          <div className="page-copy">
            Registered and observed nodes with roles, capacity, LAN peers and hostd heartbeat. Open a node to
            manage its storage and Knowledge Vault roles and its access.
          </div>
          {dashboardHostItems.length === 0 ? (
            <EmptyState title="No connected hosts" detail="Waiting for hostd registration or telemetry." />
          ) : (
            <HostCards items={dashboardHostItems} />
          )}
          <HostOverviewModal host={selectedHostOverview} />
        </>
      )}
    </section>
  );
}
