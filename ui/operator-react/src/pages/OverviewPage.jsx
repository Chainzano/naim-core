import { Link } from "react-router";
import { compactBytes, formatBytesPerSecond, formatChartGigabytesFromBytes, formatChartGigabytesFromMegabytes, formatDashboardBytesMbGb, formatDashboardMegabytesMbGb, formatTemperature, latestRatePerSecond } from "../app/format.js";
import { useOperator } from "../app/OperatorContext.jsx";
import { pagePath, planePagePath } from "../app/routes.js";
import { OnboardingCard, SummaryCard, statusDot } from "../components/common.jsx";
import { delegationPhaseLabel, delegationTaskBadge, delegationTaskTitle } from "../delegation.js";

function needsAttention(plane) {
  const state = String(plane?.state || "").toLowerCase();
  return state === "failed" || Number(plane?.failed_assignments || 0) > 0;
}

// Fleet summary. The Planes and Nodes pages hold the full lists.
export function OverviewPage() {
  const {
    activeModelCount,
    activeModelJobs,
    activeTrainingJobCount,
    apiError,
    dashboardHostItems,
    delegationEnabled,
    delegationTasks,
    globalObservationItems,
    globalObservationSummary,
    knowledgeGraphSummary,
    knowledgeVaultNavClass,
    knowledgeVaultStatusText,
    openPlaneEditor,
    openTelemetryChart,
    planes,
    runningPlaneCount,
    serverCpuLoadHistory,
    serverCpuTempHistory,
    serverDiskWriteHistory,
    serverGpuTempHistory,
    serverGpuVramHistory,
    serverHealthyHostsHistory,
    serverMemoryHistory,
    serverNetworkTxHistory,
  } = useOperator();
  const attentionPlanes = planes.filter(needsAttention);
  const planeClass = attentionPlanes.length > 0 ? "is-critical" : runningPlaneCount > 0 ? "is-healthy" : "is-booting";
  const nodeClass = globalObservationSummary.healthyNodes > 0 ? "is-healthy" : "is-booting";
  const summaryItems = [
    {
      key: "planes",
      label: "Planes",
      value: `${runningPlaneCount} running`,
      meta: `${planes.length} registered${attentionPlanes.length ? ` · ${attentionPlanes.length} need attention` : ""}`,
      className: planeClass,
    },
    {
      key: "nodes",
      label: "Nodes",
      value: `${globalObservationSummary.healthyNodes} healthy`,
      meta: `${dashboardHostItems.length} registered or observed`,
      className: nodeClass,
    },
    {
      key: "models",
      label: "Models",
      value: `${activeModelCount} in library`,
      meta: activeModelJobs > 0 ? `${activeModelJobs} active job${activeModelJobs === 1 ? "" : "s"}` : "No active jobs",
      className: activeModelJobs > 0 ? "is-warning" : "is-healthy",
    },
    {
      key: "training",
      label: "Training",
      value: `${activeTrainingJobCount} active`,
      meta: "Runs in queue or in progress",
      className: activeTrainingJobCount > 0 ? "is-warning" : "is-booting",
    },
    {
      key: "knowledge",
      label: "Knowledge",
      value: knowledgeVaultStatusText,
      meta: `${knowledgeGraphSummary.nodeCount} loaded records`,
      className: knowledgeVaultNavClass,
    },
  ];

  return (
    <section className="panel plane-overview" aria-labelledby="overview-title">
      <div className="panel-header">
        <div>
          <div className="section-label">Overview</div>
          <h2 id="overview-title">Fleet overview</h2>
        </div>
        <div className="toolbar">
          <button className="ghost-button" type="button" onClick={() => openPlaneEditor("new")}>
            New plane
          </button>
        </div>
      </div>

      {apiError ? <div className="error-banner">{apiError}</div> : null}

      <div className="dashboard-stack">
        <nav className="overview-summary-grid" aria-label="Fleet summary">
          {summaryItems.map((item) => (
            <Link key={item.key} className="summary-card overview-summary-link" to={pagePath(item.key)}>
              <span>{item.label}</span>
              <strong className="overview-summary-value">
                {statusDot(item.className)}
                <span>{item.value}</span>
              </strong>
              <small>{item.meta}</small>
            </Link>
          ))}
        </nav>

        {planes.length === 0 ? <OnboardingCard onCreatePlane={() => openPlaneEditor("new")} /> : null}

        {attentionPlanes.length > 0 ? (
          <section className="subpanel" aria-labelledby="overview-attention-title">
            <div className="subpanel-header">
              <h3 id="overview-attention-title">Planes that need attention</h3>
              <span className="subpanel-meta">Failed planes and planes with failed assignments</span>
            </div>
            <ul className="overview-attention-list">
              {attentionPlanes.map((plane) => (
                <li key={plane.name}>
                  <Link to={planePagePath(plane.name)}>{plane.name}</Link>
                  <span className="pill is-critical">
                    {statusDot("is-critical")}
                    <span>{plane.state === "failed" ? "failed" : `${plane.failed_assignments} failed assignments`}</span>
                  </span>
                </li>
              ))}
            </ul>
          </section>
        ) : null}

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
      </div>
    </section>
  );
}
