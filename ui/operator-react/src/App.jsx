import { compactBytes, formatBytesPerSecond, formatChartGigabytesFromBytes, formatChartGigabytesFromMegabytes, formatDashboardBytesMbGb, formatDashboardMegabytesMbGb, formatTemperature, formatTimeOfDay, formatTimestamp, latestRatePerSecond } from "./app/format.js";
import { peerLinkState } from "./app/nodesView.js";
import { OperatorProvider, useOperator } from "./app/OperatorContext.jsx";
import { ActionIcon } from "./components/ActionIcon.jsx";
import { EmptyState, OnboardingCard, SummaryCard, statusDot } from "./components/common.jsx";
import { HostCards, HostOverviewModal } from "./components/HostCards.jsx";
import { PlaneCards } from "./components/PlaneCards.jsx";
import { PlaneEditorDialog } from "./components/PlaneEditorDialog.jsx";
import { SkillsDialog } from "./components/SkillsDialog.jsx";
import { TelemetryChartDialog } from "./components/TelemetryChartDialog.jsx";
import { delegationPhaseLabel, delegationTaskBadge, delegationTaskTitle } from "./delegation.js";
import OperatorNavigation from "./OperatorNavigation.jsx";
import { UserStorageSection } from "./pages/access/UserStorageSection.jsx";
import { AccessPage } from "./pages/AccessPage.jsx";
import { AuthShell } from "./pages/AuthShell.jsx";
import { KnowledgePage } from "./pages/KnowledgePage.jsx";
import { ModelsPage } from "./pages/ModelsPage.jsx";
import { PlaneDetailPage } from "./pages/PlaneDetailPage.jsx";
import { PlanesPage } from "./pages/PlanesPage.jsx";
import { SettingsPage } from "./pages/SettingsPage.jsx";
import { SkillsPage } from "./pages/SkillsPage.jsx";
import { publicPath } from "./publicPath.js";

function OperatorShell() {
  const {
    activePlanes,
    apiError,
    apiHealthy,
    authState,
    closeSkillsDialog,
    dashboard,
    dashboardHostItems,
    delegationEnabled,
    delegationTasks,
    deleteSkill,
    globalObservationItems,
    globalObservationSummary,
    knowledgeGraphSummary,
    knowledgeVaultNavClass,
    knowledgeVaultNavMeta,
    lastEventName,
    lastRefreshAt,
    modelLibrary,
    modelsNavClass,
    modelsNavLabel,
    modelsNavMeta,
    navigationCollapsed,
    openPlaneDialog,
    openTelemetryChart,
    peerLinkDiagnostics,
    peerLinkDiagnosticsSummary,
    peerLinkItems,
    peerLinkSummary,
    planeDialog,
    planeNodeOptions,
    planes,
    planesNavLabel,
    planesNavMeta,
    refreshSkillsDialog,
    resolvedTelemetryChartData,
    runningPlaneCount,
    savePlaneDialog,
    saveSkillForm,
    selectedHostOverview,
    selectedPage,
    selectedPlane,
    serverCpuLoadHistory,
    serverCpuTempHistory,
    serverDiskWriteHistory,
    serverGpuTempHistory,
    serverGpuVramHistory,
    serverHealthyHostsHistory,
    serverMemoryHistory,
    serverNetworkTxHistory,
    setNavigationCollapsed,
    setPlaneDialog,
    setSelectedPage,
    setSelectedTab,
    setTelemetryChart,
    skillsDialog,
    skillsFactory,
    startCreateSkill,
    startEditSkill,
    streamHealthy,
    telemetryBrowserLatency,
    telemetryChart,
    telemetryHealthy,
    toggleSkill,
    updateSkillFormField,
    userStorage,
  } = useOperator();
  if (authState.loading) {
    return (
      <div className="app-shell auth-shell">
        <div className="starfield" aria-hidden="true" />
        <main className="auth-layout">
          <section className="panel auth-panel">
            <div className="auth-brand"><img className="brand-mark" src={publicPath("/favicon.svg")} alt="" /><span>NAIM</span></div>
            <div className="panel-header">
              <div>
                <div className="section-label">Protected Access</div>
                <h2>Loading access policy</h2>
              </div>
            </div>
          </section>
        </main>
      </div>
    );
  }

  if (!authState.authenticated) {
    return <AuthShell />;
  }

  const streamLabel = streamHealthy && telemetryHealthy ? "Streams live" : "Streams reconnecting";

  const streamTitle = selectedPlane
    ? `Controller event and telemetry streams; refreshing selected plane ${selectedPlane}.`
    : "Controller event and telemetry streams; refreshing fleet data.";

  const lastRefreshTitle = `Last refresh: ${formatTimestamp(lastRefreshAt)}`;

  const lastEventTitle = `Last event: ${lastEventName || "none"}`;

  return (
    <div className="app-shell">
      <div className="starfield" aria-hidden="true" />
      <header className="hero">
        <div className="hero-copy">
          <img className="brand-mark" src={publicPath("/favicon.svg")} alt="" />
          <div>
            <h1>NAIM</h1>
            <p className="hero-text">Models · Compute · Knowledge</p>
          </div>
        </div>
        <div className="hero-meta">
          <div className="meta-card hero-status-card">
            <span className="hero-status-user" title="Signed in as">
              {authState.user?.username || "n/a"}
              <span>{authState.user?.role || "n/a"}</span>
            </span>
            <span className="status-chip" title={apiError || "Controller API status"}>
              {statusDot(apiHealthy ? "is-healthy" : apiError ? "is-critical" : "is-booting")}
              <span>{apiHealthy ? "API" : apiError ? "API error" : "API..."}</span>
            </span>
            <span className="status-chip" title={streamTitle}>
              {statusDot(streamHealthy && telemetryHealthy ? "is-healthy" : selectedPlane ? "is-warning" : "is-booting")}
              <span>{streamLabel}</span>
            </span>
            <span className="hero-status-time hero-status-refresh" title={lastRefreshTitle}>
              Refresh {formatTimeOfDay(lastRefreshAt)}
            </span>
            <span className="hero-status-time hero-status-event" title={lastEventTitle} tabIndex={0}>
              Event {lastEventName || "none"}
            </span>
          </div>
        </div>
      </header>

      <main className={`main-grid ${navigationCollapsed ? "is-navigation-collapsed" : ""}`}>
        <OperatorNavigation collapsed={navigationCollapsed} onToggle={() => setNavigationCollapsed((value) => !value)}
          selectedPage={selectedPage} Icon={ActionIcon}
          onSelect={(page) => { setSelectedPage(page); if (page === "dashboard") setSelectedTab("status"); }}
          items={[
            { key: "dashboard", label: "Dashboard", meta: selectedPlane || "Plane detail and live status" },
            { key: "planes", label: "Planes", meta: planesNavMeta, badgeClass: runningPlaneCount > 0 ? "is-healthy" : "is-booting", badge: <>{statusDot(runningPlaneCount > 0 ? "is-healthy" : "is-booting")}<span>{planesNavLabel}</span></> },
            { key: "models", label: "Models", meta: modelsNavMeta, badgeClass: modelsNavClass, badge: <>{statusDot(modelsNavClass)}<span>{modelsNavLabel}</span></> },
            { key: "knowledge-vault", label: "Knowledge Vault", meta: knowledgeVaultNavMeta, badgeClass: knowledgeVaultNavClass, badge: <>{statusDot(knowledgeVaultNavClass)}<span>{knowledgeGraphSummary.nodeCount} items</span></> },
            { key: "skills-factory", label: "Skills Factory", meta: `${skillsFactory.items.length} canonical skill${skillsFactory.items.length === 1 ? "" : "s"}`, badgeClass: skillsFactory.items.length > 0 ? "is-healthy" : "is-booting", badge: <>{statusDot(skillsFactory.items.length > 0 ? "is-healthy" : "is-booting")}<span>{skillsFactory.items.length} items</span></> },
            { key: "access", label: "Access", meta: "Invites, SSH keys, and logout", badge: <span>{authState.user?.role || "user"}</span> },
            { key: "settings", label: "Settings", meta: "Email, model and MCP access" },
            { key: "user-storage", label: "User Storage", meta: "Secured Connection identities", badge: <span>{Array.isArray(userStorage.items) ? userStorage.items.length : 0} users</span> },
          ]} />

        {selectedPage === "planes" ? (
          <PlanesPage />
        ) : selectedPage === "models" ? (
          <ModelsPage />
        ) : selectedPage === "knowledge-vault" ? (
          <KnowledgePage />
        ) : selectedPage === "skills-factory" ? (
          <SkillsPage />
        ) : selectedPage === "user-storage" ? (
          <UserStorageSection />
        ) : selectedPage === "access" ? (
          <AccessPage />
        ) : selectedPage === "settings" ? (
          <SettingsPage />
        ) : (
          <section className="panel plane-overview">
            <div className="panel-header">
              <div>
                <div className="section-label">Dashboard</div>
                <h2>Fleet overview</h2>
              </div>
              <div className="toolbar">
                <button
                  className="ghost-button"
                  type="button"
                  onClick={() => openPlaneDialog("new")}
                >
                  New plane
                </button>
              </div>
            </div>

          {apiError ? <div className="error-banner">{apiError}</div> : null}

          <div className="dashboard-stack">
            {delegationEnabled ? (
              <section className="subpanel delegated-tasks-panel">
                <div className="subpanel-header">
                  <h3>Delegated tasks</h3>
                  <span className="subpanel-meta">
                    Task-delegation journal — remote executors are marked on every row
                  </span>
                </div>
                {!delegationTasks || delegationTasks.length === 0 ? (
                  <div className="empty-state">No delegated tasks yet.</div>
                ) : (
                  <div className="delegated-task-list" role="list">
                    {delegationTasks.map((taskItem) => {
                      const badge = delegationTaskBadge(taskItem);
                      const badgeTitle =
                        taskItem.peer === "local"
                          ? "Executed by this controller"
                          : taskItem.peer
                            ? "Executed by the approved peer controller"
                            : "Waiting for an approved executor";
                      return (
                        <div
                          className="delegated-task-row"
                          role="listitem"
                          key={taskItem.id}
                        >
                          <span
                            className="delegated-task-id"
                            title={delegationTaskTitle(taskItem)}
                          >
                            {delegationTaskTitle(taskItem)}
                          </span>
                          <span className="delegated-task-operation">
                            {taskItem.operation || "task"}
                          </span>
                          <span
                            className={badge.className}
                            title={badgeTitle}
                          >
                            {badge.label}
                          </span>
                          <span className="delegated-task-phase">
                            {delegationPhaseLabel(taskItem.phase)}
                          </span>
                        </div>
                      );
                    })}
                  </div>
                )}
              </section>
            ) : null}
              <section className="subpanel server-telemetry-panel">
                <div className="subpanel-header">
                  <h3>Server telemetry</h3>
                  <span className="subpanel-meta">
                    Host-level CPU, GPU, temperature, network, disk, and runtime posture across all observed nodes
                  </span>
                </div>
                <div className="telemetry-latency-strip">
                  <span>Receive <strong>{Math.round(telemetryBrowserLatency.receiveDelayMs || 0)} ms</strong></span>
                  <span>Parse <strong>{Number(telemetryBrowserLatency.parseMs || 0).toFixed(1)} ms</strong></span>
                  <span>Reduce <strong>{Number(telemetryBrowserLatency.reduceMs || 0).toFixed(1)} ms</strong></span>
                  <span>Apply <strong>{Number(telemetryBrowserLatency.applyMs || 0).toFixed(1)} ms</strong></span>
                </div>
                <div className="summary-grid server-summary-grid">
                  <SummaryCard
                    label="Healthy hosts"
                    value={globalObservationSummary.healthyNodes}
                    meta={`${globalObservationItems.length} observed / ${Math.max(0, globalObservationItems.length - globalObservationSummary.healthyNodes)} degraded`}
                    history={serverHealthyHostsHistory}
                    onOpenTrend={() =>
                      openTelemetryChart(
                        "Healthy hosts",
                        serverHealthyHostsHistory,
                        "Observed healthy hosts over time.",
                        null,
                        "server.healthy_hosts",
                      )
                    }
                  />
                  <SummaryCard
                    label="CPU load"
                    value={
                      globalObservationSummary.cpuLoadHostCount > 0
                        ? globalObservationSummary.totalCpuLoad1m.toFixed(2)
                        : "n/a"
                    }
                    meta={`${globalObservationSummary.cpuLoadHostCount} hosts reporting / 1m load average`}
                    history={serverCpuLoadHistory}
                    onOpenTrend={() =>
                      openTelemetryChart(
                        "CPU load",
                        serverCpuLoadHistory,
                        "Aggregate 1-minute CPU load across observed hosts.",
                        (value) => Number(value).toFixed(2),
                        "server.cpu_load_1m",
                      )
                    }
                  />
                  <SummaryCard
                    label="Memory used"
                    value={formatDashboardBytesMbGb(globalObservationSummary.usedMemoryBytes)}
                    meta={`of ${formatDashboardBytesMbGb(globalObservationSummary.totalMemoryBytes)} total`}
                    history={serverMemoryHistory}
                    onOpenTrend={() =>
                      openTelemetryChart(
                        "Memory used",
                        serverMemoryHistory,
                        "Aggregate used host memory over time.",
                        (value) => formatChartGigabytesFromBytes(value),
                        "server.used_memory_bytes",
                      )
                    }
                  />
                  <SummaryCard
                    label="GPU VRAM used"
                    value={formatDashboardMegabytesMbGb(globalObservationSummary.usedGpuVramMb)}
                    meta={
                      globalObservationSummary.totalGpuVramMb > 0
                        ? `${formatDashboardMegabytesMbGb(globalObservationSummary.totalGpuVramMb)} total across ${globalObservationSummary.gpuDeviceCount} GPUs`
                        : "no GPU telemetry"
                    }
                    history={serverGpuVramHistory}
                    onOpenTrend={() =>
                      openTelemetryChart(
                        "GPU VRAM used",
                        serverGpuVramHistory,
                        "Aggregate used GPU VRAM across observed hosts.",
                        (value) => formatChartGigabytesFromMegabytes(value),
                        "server.used_gpu_vram_mb",
                      )
                    }
                  />
                  <SummaryCard
                    label="CPU temp"
                    value={
                      globalObservationSummary.cpuTemperatureHostCount > 0
                        ? formatTemperature(globalObservationSummary.maxCpuTemperatureC)
                        : "n/a"
                    }
                    meta={`${globalObservationSummary.cpuTemperatureHostCount} hosts reporting`}
                    history={serverCpuTempHistory}
                    onOpenTrend={() =>
                      openTelemetryChart(
                        "CPU temperature",
                        serverCpuTempHistory,
                        "Highest reported CPU temperature across observed hosts.",
                        (value) => formatTemperature(value),
                        "server.max_cpu_temp_c",
                      )
                    }
                  />
                  <SummaryCard
                    label="GPU temp"
                    value={
                      globalObservationSummary.gpuTemperatureDeviceCount > 0
                        ? formatTemperature(globalObservationSummary.maxGpuTemperatureC)
                        : "n/a"
                    }
                    meta={`${globalObservationSummary.gpuTemperatureDeviceCount} GPU devices reporting`}
                    history={serverGpuTempHistory}
                    onOpenTrend={() =>
                      openTelemetryChart(
                        "GPU temperature",
                        serverGpuTempHistory,
                        "Highest reported GPU temperature across observed devices.",
                        (value) => formatTemperature(value),
                        "server.max_gpu_temp_c",
                      )
                    }
                  />
                  <SummaryCard
                    label="Network tx"
                    value={formatBytesPerSecond(latestRatePerSecond(serverNetworkTxHistory))}
                    meta={`${compactBytes(globalObservationSummary.networkTxBytes)} total transmitted`}
                    history={serverNetworkTxHistory}
                    onOpenTrend={() =>
                      openTelemetryChart(
                        "Network transmitted bytes",
                        serverNetworkTxHistory,
                        "Aggregate transmitted network bytes across observed hosts.",
                        (value) => compactBytes(value),
                        "server.network_tx_bytes",
                      )
                    }
                  />
                  <SummaryCard
                    label="Disk writes"
                    value={formatBytesPerSecond(latestRatePerSecond(serverDiskWriteHistory))}
                    meta={`${compactBytes(globalObservationSummary.diskWriteBytes)} total written`}
                    history={serverDiskWriteHistory}
                    onOpenTrend={() =>
                      openTelemetryChart(
                        "Disk written bytes",
                        serverDiskWriteHistory,
                        "Aggregate written disk bytes across observed hosts.",
                        (value) => compactBytes(value),
                        "server.disk_write_bytes",
                      )
                    }
                  />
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

              <section className="subpanel dashboard-hosts-panel">
                <div className="subpanel-header">
                  <h3>Naim nodes</h3>
                  <span className="subpanel-meta">
                    Registered and observed nodes with roles, capacity, LAN peers, and hostd heartbeat.
                  </span>
                </div>
                {dashboardHostItems.length === 0 ? (
                  <EmptyState title="No connected hosts" detail="Waiting for hostd registration or telemetry." />
                ) : (
                  <HostCards items={dashboardHostItems} />
                )}
              </section>

              <section className="subpanel dashboard-planes-panel">
                <div className="subpanel-header">
                  <h3>Active planes</h3>
                  <span className="subpanel-meta">
                    Running and transitional planes with quick controls. Click a plane to open its detailed dashboard.
                  </span>
                </div>
                {activePlanes.length === 0 ? (
                  planes.length === 0 ? (
                    <OnboardingCard onCreatePlane={() => openPlaneDialog("new")} />
                  ) : (
                    <EmptyState
                      title="No active planes"
                      detail="Stopped planes remain available on the Planes page. Start one to bring it back into the active fleet view."
                    />
                  )
                ) : (
                  <PlaneCards planeItems={activePlanes} deleteTargetPage={"dashboard"} />
                )}
              </section>
            </div>
          </section>
        )}
      </main>
      {<PlaneDetailPage />}
      {<HostOverviewModal host={selectedHostOverview} />}
      <TelemetryChartDialog
        chart={{
          ...telemetryChart,
          data: resolvedTelemetryChartData,
        }}
        onClose={() =>
          setTelemetryChart({
            open: false,
            title: "",
            meta: "",
            historyKey: "",
            data: [],
            valueFormatter: null,
          })
        }
      />
      <PlaneEditorDialog
        dialog={planeDialog}
        setDialog={setPlaneDialog}
        onClose={() =>
          setPlaneDialog({
            open: false,
            mode: "new",
            planeName: "",
            text: "",
            form: null,
            originalSkillsEnabled: false,
            showValidation: false,
            busy: false,
            error: "",
          })
        }
        onSave={savePlaneDialog}
        modelLibraryItems={modelLibrary.items || []}
        hostdHosts={planeNodeOptions}
        peerLinks={dashboard?.peer_links || null}
        skillsFactoryItems={skillsFactory.items || []}
        skillsFactoryGroups={skillsFactory.groups || []}
        userStorageItems={userStorage.items || []}
      />
      <SkillsDialog
        dialog={skillsDialog}
        onClose={closeSkillsDialog}
        onRefresh={() => refreshSkillsDialog()}
        onStartCreate={startCreateSkill}
        onEdit={startEditSkill}
        onFormChange={updateSkillFormField}
        onSave={saveSkillForm}
        onToggle={toggleSkill}
        onDelete={deleteSkill}
      />
    </div>
  );
}

export default function App() {
  return (
    <OperatorProvider>
      <OperatorShell />
    </OperatorProvider>
  );
}
