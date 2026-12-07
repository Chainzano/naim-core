import { compactBytes, formatDashboardBytesMbGb, formatTimestamp, yesNo } from "../app/format.js";
import { bootstrapModelSourceLabel, bootstrapModelTargetPath } from "../app/modelLibraryView.js";
import { nodeStatusLabel } from "../app/nodesView.js";
import { useEffect } from "react";
import { Link, useParams, useSearchParams } from "react-router";
import { useOperator } from "../app/OperatorContext.jsx";
import { pagePath } from "../app/routes.js";
import { alertSeverityClass, browsingIndicatorCompact, browsingTraceCompact, compactSkillList, eventSeverityClass, instanceRole, interactionReasonMessage, runtimeIndicatorClass } from "../app/planeView.js";
import { EmptyState, SummaryCard, statusDot } from "../components/common.jsx";
import { PlaneKnowledgeTab } from "./plane/PlaneKnowledgeTab.jsx";
import { PlaneOfficeTab } from "./plane/PlaneOfficeTab.jsx";

export function PlaneDetailPage() {
  const { planeName: routePlaneName = "" } = useParams();
  const {
    planesLoaded,
    actionBusy,
    alertItems,
    alertSummary,
    apiError,
    assignmentItems,
    browsingSummaryMeta,
    browsingSummaryValue,
    chatBusy,
    chatError,
    chatInput,
    chatLanguage,
    chatLanguageOptions,
    chatMessages,
    chatTranscriptEndRef,
    chatTranscriptRef,
    loading,
    dashboard,
    dashboardBrowsingSummary,
    desiredState,
    diskItems,
    displayedInstanceCount,
    displayedInstances,
    draggingDivider,
    executePlaneAction,
    filteredEvents,
    formattedSkillsSummary,
    handleChatInputKeyDown,
    instanceRoleSummary,
    instances,
    planeLinks,
    interactionPaneWidth,
    interactionReady,
    interactionSplitRef,
    interactionStatus,
    llmPlane,
    missingRuntimeNodes,
    nodeItems,
    notReadyNodes,
    observationItems,
    observedInstances,
    observedRuntime,
    officeEnabled,
    openPlaneEditor,
    navigate,
    openTelemetryChart,
    operationProgress,
    planeAlertHistory,
    planeMetricPrefix,
    planeMode,
    planeObservedInstancesHistory,
    planeReadyNodesHistory,
    planeRecord,
    planeRolloutHistory,
    readyNodes,
    rebalanceItems,
    rolloutItems,
    runtimeSummary,
    selectedPlane,
    selectedPlaneDeleting,
    selectedTab,
    sendChatPrompt,
    setChatInput,
    setChatLanguage,
    setDraggingDivider,
    setSelectedTab,
    skillsEnabled,
    stopChatStream,
  } = useOperator();
  // The campus opens the office of a plane with ?tab=office. The tab is
  // available only after the plane state shows the office.
  const [searchParams] = useSearchParams();
  const requestedTab = searchParams.get("tab");
  useEffect(() => {
    if (requestedTab === "office" && officeEnabled) setSelectedTab("office");
  }, [requestedTab, officeEnabled, setSelectedTab]);
  if (!selectedPlane || !planeRecord) {
    return (
      <section className="panel page-panel" aria-labelledby="plane-detail-title">
        <div className="panel-header">
          <div>
            <div className="section-label">Plane detail</div>
            <h2 id="plane-detail-title">{routePlaneName}</h2>
          </div>
          <Link className="ghost-button" to={pagePath("planes")}>All planes</Link>
        </div>
        {apiError ? (
          <div className="error-banner" role="alert">{apiError}</div>
        ) : loading || !planesLoaded ? (
          <div className="empty-state" role="status">Loading plane…</div>
        ) : (
          <EmptyState title="Plane not found" detail="The controller has no plane with this name. Open the plane registry to select another plane." />
        )}
      </section>
    );
  }

  return (
      <section
        className="panel page-panel plane-detail-page"
        aria-labelledby="plane-detail-title"
      >
        <div className="panel-header">
          <div>
            <div className="section-label">Plane detail</div>
            <h2 id="plane-detail-title">{selectedPlane}</h2>
          </div>
          <div className="toolbar">
            {(() => {
              const canRestart = planeRecord?.state === "running" && planeRecord?.staged_update;
              return (
            <button
              className="ghost-button"
              type="button"
              onClick={() => executePlaneAction(canRestart ? "restart" : "start")}
              disabled={
                actionBusy !== "" ||
                (planeRecord?.state === "running" && !canRestart) ||
                selectedPlaneDeleting
              }
            >
              {canRestart ? "Restart plane" : "Start plane"}
            </button>
              );
            })()}
            <button
              className="ghost-button"
              type="button"
              onClick={() => executePlaneAction("stop")}
              disabled={
                actionBusy !== "" ||
                planeRecord?.state === "stopped" ||
                selectedPlaneDeleting
              }
            >
              Stop plane
            </button>
            <button
              className="ghost-button"
              type="button"
              onClick={() => openPlaneEditor("edit", selectedPlane)}
              disabled={actionBusy !== ""}
            >
              Edit plane
            </button>
            <button
              className="ghost-button"
              type="button"
              onClick={() => openPlaneEditor("edit", selectedPlane, "model")}
              disabled={actionBusy !== ""}
            >
              Change model or engine
            </button>
            {skillsEnabled ? (
              <button
                className="ghost-button"
                type="button"
                onClick={() => navigate(`${pagePath("skills")}?plane=${encodeURIComponent(selectedPlane)}`)}
                disabled={actionBusy !== ""}
              >
                Skills
              </button>
            ) : null}
            <Link className="ghost-button" to={pagePath("planes")}>
              All planes
            </Link>
          </div>
        </div>

        <div className="tab-strip" role="tablist" aria-label="Plane detail tabs">
          <button
            className={`tab-button ${selectedTab === "status" ? "is-active" : ""}`}
            type="button"
            role="tab"
            aria-selected={selectedTab === "status"}
            onClick={() => setSelectedTab("status")}
          >
            <span className="tab-button-title">Status</span>
            <span className="tab-button-meta">Plane, nodes, rollout, events</span>
          </button>
          {llmPlane ? (
            <button
              className={`tab-button ${selectedTab === "interaction" ? "is-active" : ""}`}
              type="button"
              role="tab"
              aria-selected={selectedTab === "interaction"}
              onClick={() => setSelectedTab("interaction")}
            >
              <span className="tab-button-title">Interaction</span>
              <span className="tab-button-meta">Chat with the running model</span>
            </button>
          ) : null}
          {llmPlane ? (
            <button
              className={`tab-button ${selectedTab === "knowledge" ? "is-active" : ""}`}
              type="button"
              role="tab"
              aria-selected={selectedTab === "knowledge"}
              onClick={() => setSelectedTab("knowledge")}
            >
              <span className="tab-button-title">Knowledge</span>
              <span className="tab-button-meta">Vault graph and enrichment</span>
            </button>
          ) : null}
          {officeEnabled ? (
            <button
              className={`tab-button ${selectedTab === "office" ? "is-active" : ""}`}
              type="button"
              role="tab"
              aria-selected={selectedTab === "office"}
              onClick={() => setSelectedTab("office")}
            >
              <span className="tab-button-title">Office</span>
              <span className="tab-button-meta">Agents, goals and approvals</span>
            </button>
          ) : null}
        </div>

        {apiError ? <div className="error-banner">{apiError}</div> : null}

        {selectedTab === "status" ? (
          <div className="dashboard-plane-detail-scroll">
            <div className="summary-grid">
              <SummaryCard
                label="Ready nodes"
                value={readyNodes}
                meta={`${dashboard?.plane?.node_count ?? 0} total / ${notReadyNodes} not ready`}
                history={planeReadyNodesHistory}
                  onOpenTrend={() =>
                    openTelemetryChart(
                      "Plane ready nodes",
                      planeReadyNodesHistory,
                      `Plane ${selectedPlane || "n/a"} readiness over time.`,
                      null,
                      `${planeMetricPrefix}.ready_nodes`,
                    )
                  }
                />
              <SummaryCard
                label="Observed instances"
                value={displayedInstanceCount}
                meta={instanceRoleSummary}
                history={planeObservedInstancesHistory}
                  onOpenTrend={() =>
                    openTelemetryChart(
                      "Plane observed instances",
                      planeObservedInstancesHistory,
                      `Plane ${selectedPlane || "n/a"} observed instance count over time.`,
                      null,
                      `${planeMetricPrefix}.observed_instances`,
                    )
                  }
                />
              <SummaryCard
                label="Skills"
                value={formattedSkillsSummary.value}
                meta={formattedSkillsSummary.meta}
              />
              <SummaryCard
                label="Browsing"
                value={browsingSummaryValue}
                meta={browsingSummaryMeta}
              />
              <SummaryCard
                label="Rollout actions"
                value={dashboard?.rollout?.total_actions ?? 0}
                meta={`${dashboard?.rollout?.loop_status ?? "n/a"} / ${dashboard?.rollout?.loop_reason ?? "n/a"}`}
                history={planeRolloutHistory}
                  onOpenTrend={() =>
                    openTelemetryChart(
                      "Plane rollout actions",
                      planeRolloutHistory,
                      `Plane ${selectedPlane || "n/a"} rollout queue size over time.`,
                      null,
                      `${planeMetricPrefix}.rollout_actions`,
                    )
                  }
                />
              <SummaryCard
                label="Alerts"
                value={alertSummary.total ?? 0}
                meta={`${alertSummary.critical ?? 0} critical / ${alertSummary.warning ?? 0} warning / ${alertSummary.booting ?? 0} booting`}
                history={planeAlertHistory}
                  onOpenTrend={() =>
                    openTelemetryChart(
                      "Plane alerts",
                      planeAlertHistory,
                      `Plane ${selectedPlane || "n/a"} alert count over time.`,
                      null,
                      `${planeMetricPrefix}.alerts`,
                    )
                  }
                />
            </div>

            {operationProgress ? (
              <section className="action-progress-card">
                <div className="card-row">
                  <div>
                    <div className="section-label">Current action</div>
                    <strong>{operationProgress.label}</strong>
                  </div>
                  <span
                    className={`tag ${operationProgress.failed ? "is-critical" : operationProgress.complete ? "is-healthy" : "is-booting"}`}
                  >
                    {statusDot(
                      operationProgress.failed
                        ? "is-critical"
                        : operationProgress.complete
                          ? "is-healthy"
                          : "is-booting",
                    )}
                    <span>{operationProgress.progress}%</span>
                  </span>
                </div>
                <div className="progress-track" aria-hidden="true">
                  <div
                    className={`progress-fill ${operationProgress.failed ? "is-failed" : operationProgress.complete ? "is-complete" : ""}`}
                    style={{ width: `${operationProgress.progress}%` }}
                  />
                </div>
                <div className="progress-detail">{operationProgress.detail}</div>
              </section>
            ) : null}

            <div className="panel-grid">
              <section className="subpanel">
                <div className="subpanel-header">
                  <h3>Plane config</h3>
                  <span className="subpanel-meta">Desired config, applied config, and bootstrap model</span>
                </div>
                <div className="list-card">
                  <div className="metric-grid compact-metric-grid">
                    <div className="metric-row"><span>Lifecycle state</span><strong>{planeRecord.state || "n/a"}</strong></div>
                    <div className="metric-row"><span>Plane mode</span><strong>{planeMode}</strong></div>
                    <div className="metric-row"><span>Desired generation</span><strong>{planeRecord.generation ?? "n/a"}</strong></div>
                    <div className="metric-row"><span>Applied generation</span><strong>{planeRecord.applied_generation ?? 0}</strong></div>
                    <div className="metric-row"><span>Pending restart</span><strong>{planeRecord.staged_update ? "yes" : "no"}</strong></div>
                    <div className="metric-row"><span>Shared disk</span><strong>{desiredState?.plane_shared_disk_name || "n/a"}</strong></div>
                    <div className="metric-row"><span>Control root</span><strong>{desiredState?.control_root || "n/a"}</strong></div>
                    <div className="metric-row"><span>Bootstrap source</span><strong>{bootstrapModelSourceLabel(desiredState?.bootstrap_model)}</strong></div>
                    <div className="metric-row"><span>Bootstrap target</span><strong>{bootstrapModelTargetPath(desiredState)}</strong></div>
                  </div>
                </div>
              </section>

              <section className="subpanel">
                <div className="subpanel-header">
                  <h3>Operational watch</h3>
                  <span className="subpanel-meta">Live rollout, failure, and readiness signals</span>
                </div>
                <div className="list-column">
                  <article className="list-card">
                    <div className="card-row">
                      <strong>Runtime state</strong>
                      <span className={`tag ${notReadyNodes > 0 ? "is-warning" : "is-healthy"}`}>
                        {statusDot(notReadyNodes > 0 ? "is-warning" : "is-healthy")}
                        <span>{notReadyNodes > 0 ? "degraded" : "stable"}</span>
                      </span>
                    </div>
                    <div className="metric-grid compact-metric-grid">
                      <div className="metric-row"><span>Observed nodes</span><strong>{runtimeSummary.observed_nodes ?? observationItems.length}</strong></div>
                      <div className="metric-row"><span>Ready nodes</span><strong>{readyNodes}</strong></div>
                      <div className="metric-row"><span>KV cache</span><strong>{formatDashboardBytesMbGb(runtimeSummary.kv_cache_bytes)}</strong></div>
                      <div className="metric-row"><span>TurboQuant</span><strong>{runtimeSummary.turboquant_enabled ? `${runtimeSummary.active_cache_type_k || "?"}/${runtimeSummary.active_cache_type_v || "?"}` : "off"}</strong></div>
                      <div className="metric-row"><span>Observed instances</span><strong>{observedInstances.length}</strong></div>
                      <div className="metric-row"><span>Missing runtime payload</span><strong>{missingRuntimeNodes}</strong></div>
                    </div>
                  </article>
                  {alertItems.length === 0 ? (
                    <EmptyState
                      title="No active alerts"
                      detail="Plane is currently stable from the controller point of view."
                    />
                  ) : (
                    alertItems.map((alert, index) => {
                      const severityClass = alertSeverityClass(alert.severity);
                      return (
                        <article
                          className={`list-card alert-card ${severityClass}`}
                          key={`${alert.kind}-${alert.node_name || "global"}-${alert.assignment_id || alert.event_id || index}`}
                        >
                          <div className="card-row">
                            <strong>{alert.title}</strong>
                            <span className={`tag ${severityClass}`}>
                              {statusDot(severityClass)}
                              <span>{alert.severity}</span>
                            </span>
                          </div>
                          <div className="list-detail">
                            <div>{alert.detail || "n/a"}</div>
                            {alert.node_name ? <div>node {alert.node_name}</div> : null}
                            {alert.worker_name ? <div>worker {alert.worker_name}</div> : null}
                            <div>{alert.kind}</div>
                          </div>
                        </article>
                      );
                    })
                  )}
                </div>
              </section>

              <section className="subpanel">
                <div className="subpanel-header">
                  <h3>Isolated browsing</h3>
                  <span className="subpanel-meta">Plane-scoped broker status and browser-session posture</span>
                </div>
                <div className="list-card">
                  <div className="metric-grid compact-metric-grid">
                    <div className="metric-row"><span>Enabled</span><strong>{yesNo(dashboardBrowsingSummary?.browsing_enabled)}</strong></div>
                    <div className="metric-row"><span>Ready</span><strong>{yesNo(dashboardBrowsingSummary?.browsing_ready)}</strong></div>
                    <div className="metric-row"><span>Browser sessions</span><strong>{yesNo(dashboardBrowsingSummary?.browser_session_enabled)}</strong></div>
                    <div className="metric-row"><span>Container</span><strong>{dashboardBrowsingSummary?.browsing_container_name || "n/a"}</strong></div>
                    <div className="metric-row"><span>Reason</span><strong>{dashboardBrowsingSummary?.reason || "n/a"}</strong></div>
                    <div className="metric-row"><span>Target</span><strong>{dashboardBrowsingSummary?.browsing_target || "n/a"}</strong></div>
                  </div>
                </div>
              </section>

              <section className="subpanel">
                <div className="subpanel-header">
                  <h3>Instances</h3>
                  <span className="subpanel-meta">Desired configuration</span>
                </div>
                <div className="instance-grid">
                  {instances.length === 0 ? (
                    <EmptyState title="No instances" />
                  ) : (
                    displayedInstances.map((instance) => (
                      <article className="instance-card" key={instance.name}>
                        <div className="card-row">
                          <strong>{instance.name}</strong>
                          <span className="tag">{instanceRole(instance)}</span>
                        </div>
                        <div className="metric-grid">
                          <div className="metric-row"><span>Node</span><strong>{instance.node_name || "auto"}</strong></div>
                          <div className="metric-row"><span>GPU</span><strong>{instance.gpu_device || "auto"}</strong></div>
                          <div className="metric-row"><span>Share</span><strong>{instance.share_mode || "n/a"}</strong></div>
                          <div className="metric-row"><span>Fraction</span><strong>{instance.gpu_fraction ?? "n/a"}</strong></div>
                          <div className="metric-row"><span>Placement</span><strong>{instance.placement_mode || "n/a"}</strong></div>
                          <div className="metric-row"><span>Memory cap</span><strong>{instance.memory_cap_mb ? `${instance.memory_cap_mb} MB` : "n/a"}</strong></div>
                        </div>
                      </article>
                    ))
                  )}
                </div>
              </section>

              {planeLinks.length > 0 ? (
                <section className="subpanel">
                  <div className="subpanel-header">
                    <h3>Plane links</h3>
                    <span className="subpanel-meta">Replicas on other nodes</span>
                  </div>
                  <div className="instance-grid">
                    {planeLinks.map((link) => (
                      <article className="instance-card" key={link.name}>
                        <div className="card-row">
                          <strong>{link.name}</strong>
                          <span className={`tag ${link.linkAddress ? "is-healthy" : "is-warning"}`}>
                            {link.linkAddress ? "link" : "no address"}
                          </span>
                        </div>
                        <div className="metric-grid">
                          <div className="metric-row"><span>Gateway node</span><strong>{link.fromNode}</strong></div>
                          <div className="metric-row"><span>Replica node</span><strong>{link.toNode}</strong></div>
                          <div className="metric-row"><span>Port</span><strong>{link.port}</strong></div>
                          <div className="metric-row"><span>Link address</span><strong>{link.linkAddress || "missing"}</strong></div>
                        </div>
                        {link.linkAddress ? null : (
                          <p className="field-hint is-warning">
                            Set NAIM_HOSTD_LINK_ADDRESS on {link.toNode}, or let its hostd send a heartbeat.
                          </p>
                        )}
                      </article>
                    ))}
                  </div>
                </section>
              ) : null}

              <section className="subpanel">
                <div className="subpanel-header">
                  <h3>Nodes</h3>
                  <span className="subpanel-meta">Availability and runtime posture</span>
                </div>
                <div className="node-grid">
                  {nodeItems.length === 0 ? (
                    <EmptyState title="No nodes in current plane" />
                  ) : (
                    nodeItems.map((node) => {
                      const derivedRuntime = observedRuntime.nodeRuntime.get(node.node_name);
                      const effectiveRuntimeLaunchReady =
                        node.runtime_launch_ready !== null && node.runtime_launch_ready !== undefined
                          ? node.runtime_launch_ready
                          : derivedRuntime?.runtimeLaunchReady;
                      const effectiveRuntimePhase =
                        node.runtime_phase || derivedRuntime?.runtimePhase || "pending";
                      const effectiveIndicatorClass = runtimeIndicatorClass(
                        effectiveRuntimeLaunchReady,
                        node.health,
                      );
                      return (
                        <article className="node-card" key={node.node_name}>
                          <div className="card-row">
                            <strong>{node.node_name}</strong>
                            <div className={`pill ${effectiveIndicatorClass}`}>
                              {statusDot(effectiveIndicatorClass)}
                              <span>{nodeStatusLabel(effectiveRuntimeLaunchReady, effectiveRuntimePhase, node.health)}</span>
                            </div>
                          </div>
                          <div className="metric-grid">
                            <div className="metric-row"><span>Availability</span><strong>{node.availability || "active"}</strong></div>
                            <div className="metric-row"><span>Status</span><strong>{node.status || "n/a"}</strong></div>
                            <div className="metric-row"><span>Runtime</span><strong>{effectiveRuntimePhase}</strong></div>
                            <div className="metric-row"><span>Launch ready</span><strong>{yesNo(effectiveRuntimeLaunchReady)}</strong></div>
                            <div className="metric-row"><span>GPU count</span><strong>{node.gpu_count ?? "n/a"}</strong></div>
                            <div className="metric-row"><span>Telemetry degraded</span><strong>{yesNo(node.telemetry_degraded)}</strong></div>
                          </div>
                        </article>
                      );
                    })
                  )}
                </div>
              </section>

              <section className="subpanel">
                <div className="subpanel-header">
                  <h3>Assignments</h3>
                  <span className="subpanel-meta">Latest per node</span>
                </div>
                <div className="assignment-grid">
                  {assignmentItems.length === 0 ? (
                    <EmptyState title="No assignment activity" />
                  ) : (
                    assignmentItems.map((item) => (
                      <article className="assignment-card" key={item.node_name}>
                        <div className="card-row">
                          <strong>{item.node_name}</strong>
                          <span className="tag">{item.latest_status}</span>
                        </div>
                        <div className="metric-grid">
                          <div className="metric-row"><span>Assignment</span><strong>#{item.latest_assignment_id}</strong></div>
                          <div className="metric-row"><span>Pending</span><strong>{item.pending}</strong></div>
                          <div className="metric-row"><span>Claimed</span><strong>{item.claimed}</strong></div>
                          <div className="metric-row"><span>Failed</span><strong>{item.failed}</strong></div>
                        </div>
                      </article>
                    ))
                  )}
                </div>
              </section>

              <section className="subpanel">
                <div className="subpanel-header">
                  <h3>Rollout actions</h3>
                  <span className="subpanel-meta">Deferred scheduler workflow</span>
                </div>
                <div className="list-column">
                  {rolloutItems.length === 0 ? (
                    <EmptyState title="No rollout actions" />
                  ) : (
                    rolloutItems.map((action) => (
                      <article className="list-card" key={action.id}>
                        <div className="card-row">
                          <strong>{action.worker_name}</strong>
                          <span className="tag">{action.status}</span>
                        </div>
                        <div className="list-detail">
                          <div>step {action.step}</div>
                          <div>{action.action}</div>
                          <div>
                            {action.target_node_name || "n/a"}:{action.target_gpu_device || "n/a"}
                          </div>
                          <div>{action.reason || "n/a"}</div>
                        </div>
                      </article>
                    ))
                  )}
                </div>
              </section>

              <section className="subpanel">
                <div className="subpanel-header">
                  <h3>Rebalance plan</h3>
                  <span className="subpanel-meta">Current scheduler proposals</span>
                </div>
                <div className="list-column">
                  {rebalanceItems.length === 0 ? (
                    <EmptyState title="No rebalance entries" />
                  ) : (
                    rebalanceItems.map((item) => (
                      <article className="list-card" key={item.worker_name}>
                        <div className="card-row">
                          <strong>{item.worker_name}</strong>
                          <span className="tag">{item.decision}</span>
                        </div>
                        <div className="list-detail">
                          <div>{item.state}</div>
                          <div>{item.action || "n/a"}</div>
                          <div>
                            {(item.current_node_name || "n/a")}:{item.current_gpu_device || "n/a"} →{" "}
                            {(item.target_node_name || "n/a")}:{item.target_gpu_device || "n/a"}
                          </div>
                          <div>{item.gate_reason || `score ${item.score}`}</div>
                        </div>
                      </article>
                    ))
                  )}
                </div>
              </section>

              <section className="subpanel">
                <div className="subpanel-header">
                  <h3>Disk state</h3>
                  <span className="subpanel-meta">Desired vs realized storage</span>
                </div>
                <div className="list-column">
                  {diskItems.length === 0 ? (
                    <EmptyState title="No disk state" />
                  ) : (
                    diskItems.map((item) => (
                      <article className="list-card" key={`${item.disk_name}@${item.node_name}`}>
                        <div className="card-row">
                          <strong>{item.disk_name}</strong>
                          <span className="tag">{item.realized_state || "unknown"}</span>
                        </div>
                        <div className="list-detail">
                          <div>{item.node_name}</div>
                          <div>{item.kind || item.desired_state || "disk"}</div>
                          <div>
                            used {compactBytes(item.usage_bytes?.used_bytes)} / total{" "}
                            {compactBytes(item.usage_bytes?.total_bytes)}
                          </div>
                          <div>
                            io {compactBytes(item.io_bytes?.read_bytes)} read /{" "}
                            {compactBytes(item.io_bytes?.write_bytes)} write
                          </div>
                        </div>
                      </article>
                    ))
                  )}
                </div>
              </section>

              <section className="subpanel event-panel">
                <div className="subpanel-header">
                  <h3>Recent events</h3>
                  <span className="subpanel-meta">Plane-scoped persisted event log</span>
                </div>
                <div className="event-list">
                  {filteredEvents.length === 0 ? (
                    <EmptyState
                      title="No operator-facing events"
                      detail="Routine host observation noise is hidden from this view."
                    />
                  ) : (
                    filteredEvents.map((event) => (
                      <article className={`event-card ${eventSeverityClass(event.severity)}`} key={event.id}>
                        <div className="card-row">
                          <strong>
                            {event.category}.{event.event_type}
                          </strong>
                          <span className="tag">{event.severity}</span>
                        </div>
                        <div className="event-meta">
                          <span>{formatTimestamp(event.created_at)}</span>
                          {event.node_name ? <span>{event.node_name}</span> : null}
                          {event.worker_name ? <span>{event.worker_name}</span> : null}
                        </div>
                        <p className="event-message">{event.message || "n/a"}</p>
                      </article>
                    ))
                  )}
                </div>
              </section>
            </div>
          </div>
        ) : selectedTab === "knowledge" ? (
          <PlaneKnowledgeTab />
        ) : selectedTab === "office" ? (
          <PlaneOfficeTab key={selectedPlane} planeName={selectedPlane} />
        ) : (
          <div className="dashboard-plane-detail-scroll">
            <div
              className="interaction-layout"
              ref={interactionSplitRef}
              style={{ gridTemplateColumns: `${interactionPaneWidth}% 14px minmax(0, 1fr)` }}
            >
              <section className="subpanel interaction-panel">
                <div className="subpanel-header">
                  <h3>Interaction</h3>
                  <span className="subpanel-meta">Controller-proxied chat with the active model</span>
                </div>
                <div className="list-card interaction-status-card">
                  <div className="metric-grid compact-metric-grid">
                    <div className="metric-row"><span>Plane mode</span><strong>{planeMode}</strong></div>
                    <div className="metric-row"><span>Plane state</span><strong>{interactionStatus?.plane_state || planeRecord.state || "n/a"}</strong></div>
                    <div className="metric-row"><span>Ready</span><strong>{interactionReady ? "yes" : "no"}</strong></div>
                    <div className="metric-row"><span>Model</span><strong>{interactionStatus?.served_model_name || interactionStatus?.active_model_id || "n/a"}</strong></div>
                    <div className="metric-row"><span>KV Cache</span><strong>{formatDashboardBytesMbGb(interactionStatus?.kv_cache_bytes ?? runtimeSummary.kv_cache_bytes)}</strong></div>
                    <div className="metric-row"><span>TurboQuant</span><strong>{interactionStatus?.turboquant_enabled ? `${interactionStatus?.active_cache_type_k || "?"}/${interactionStatus?.active_cache_type_v || "?"}` : "off"}</strong></div>
                    <div className="metric-row"><span>Default language</span><strong>{desiredState?.interaction?.default_response_language || interactionStatus?.default_response_language || "n/a"}</strong></div>
                    <div className="metric-row"><span>Follow user language</span><strong>{yesNo(desiredState?.interaction?.follow_user_language ?? interactionStatus?.follow_user_language)}</strong></div>
                  </div>
                  <div className="metric-row"><span>System prompt</span><strong>{desiredState?.interaction?.system_prompt ? "configured" : "not configured"}</strong></div>
                  {!interactionReady ? (
                    <EmptyState
                      title="Interaction unavailable"
                      detail={interactionReasonMessage(interactionStatus)}
                    />
                  ) : null}
                </div>
              </section>

              <div
                className={`interaction-divider ${draggingDivider ? "is-dragging" : ""}`}
                role="separator"
                aria-orientation="vertical"
                onMouseDown={() => setDraggingDivider(true)}
              >
                <span className="interaction-divider-handle" />
              </div>

              <section className="subpanel chat-panel">
                <div className="subpanel-header">
                  <h3>Chat</h3>
                  <span className="subpanel-meta">Session-only transcript</span>
                </div>
                <div className="chat-transcript" ref={chatTranscriptRef}>
                  {chatMessages.length === 0 ? (
                    <EmptyState
                      title="No chat turns yet"
                      detail="Send a prompt to test the running model through the controller proxy."
                    />
                  ) : (
                    chatMessages.map((message) => (
                      <article
                        className={`chat-message ${message.role === "assistant" ? "is-assistant" : "is-user"}`}
                        key={message.id}
                      >
                        <div className="card-row">
                          <strong>{message.role === "assistant" ? "Assistant" : "User"}</strong>
                          {message.metrics ? (
                            <span className="tag">
                              {Math.round(message.metrics.latencyMs)} ms / {message.metrics.completionTokens} tok /{" "}
                              {message.metrics.tokensPerSecond.toFixed(1)} tok/s
                            </span>
                          ) : null}
                        </div>
                        {message.role === "assistant" && message.browsing ? (
                          <div className="chat-browsing-line">
                            {browsingIndicatorCompact(message.browsing) ? (
                              <span
                                className={`tag chat-browsing-tag chat-browsing-${(message.browsing.lookup_state || "disabled").replace(/_/g, "-")}`}
                                title={message.browsing?.indicator?.label || "Web execution state"}
                              >
                                {browsingIndicatorCompact(message.browsing)}
                              </span>
                            ) : null}
                            {browsingTraceCompact(message.browsing) ? (
                              <span className="chat-browsing-trace">{browsingTraceCompact(message.browsing)}</span>
                            ) : null}
                          </div>
                        ) : null}
                        {message.role === "assistant" && message.enrichment ? (
                          <div className="chat-enrichment-line">
                            {compactSkillList(message.enrichment.appliedSkills) ? (
                              <span>skills {compactSkillList(message.enrichment.appliedSkills)}</span>
                            ) : null}
                            {message.enrichment.knowledge ? <span>knowledge context attached</span> : null}
                            {message.enrichment.compression ? <span>compression active</span> : null}
                          </div>
                        ) : null}
                        <p className="chat-message-text">
                          {message.content || (message.role === "assistant" && chatBusy ? "Streaming..." : "")}
                        </p>
                        {message.error ? <div className="chat-error-line">{message.error}</div> : null}
                        {message.session ? (
                          <div className="chat-metrics-line">
                            session {message.session.status || "in_progress"}
                            {message.session.segmentCount
                              ? ` / ${message.session.segmentCount} segment${message.session.segmentCount === 1 ? "" : "s"}`
                              : ""}
                            {message.session.continuationCount
                              ? ` / ${message.session.continuationCount} continuation${message.session.continuationCount === 1 ? "" : "s"}`
                              : ""}
                            {message.session.stopReason ? ` / ${message.session.stopReason}` : ""}
                          </div>
                        ) : null}
                        {message.metrics ? (
                          <div className="chat-metrics-line">total {message.metrics.totalTokens} tokens</div>
                        ) : null}
                      </article>
                    ))
                  )}
                  <div ref={chatTranscriptEndRef} aria-hidden="true" />
                </div>
                <div className="chat-composer">
                  <div className="chat-toolbar">
                    <label className="field-label chat-language-field">
                      <span>Language</span>
                      <select
                        className="chat-language-select"
                        value={chatLanguage}
                        onChange={(event) => setChatLanguage(event.target.value)}
                        disabled={chatBusy}
                      >
                        {chatLanguageOptions.map((option) => (
                          <option value={option.value} key={option.value}>
                            {option.label}
                          </option>
                        ))}
                      </select>
                    </label>
                    <span className="composer-hint">Enter to send, Shift+Enter for a new line</span>
                  </div>
                  <textarea
                    className="editor-textarea chat-input"
                    value={chatInput}
                    onChange={(event) => setChatInput(event.target.value)}
                    onKeyDown={handleChatInputKeyDown}
                    placeholder="Ask the running model a question"
                    disabled={!interactionReady || chatBusy}
                  />
                  <div className="toolbar skills-factory-card-actions">
                    <button
                      className="ghost-button"
                      type="button"
                      onClick={sendChatPrompt}
                      disabled={!interactionReady || chatBusy || !chatInput.trim()}
                    >
                      Send
                    </button>
                    <button className="ghost-button" type="button" onClick={stopChatStream} disabled={!chatBusy}>
                      Stop
                    </button>
                  </div>
                  {chatError ? <div className="error-banner">{chatError}</div> : null}
                </div>
              </section>
            </div>
          </div>
        )}
      </section>
  );
}
