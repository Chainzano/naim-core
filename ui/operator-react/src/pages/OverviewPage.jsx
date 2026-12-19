import { useEffect, useState } from "react";
import { Link } from "react-router";
import { fetchJson, queryPath } from "../app/api.js";
import {
  compactBytes,
  formatBytesPerSecond,
  formatChartGigabytesFromBytes,
  formatChartGigabytesFromMegabytes,
  formatDashboardBytesMbGb,
  formatDashboardMegabytesMbGb,
  formatTemperature,
  formatTimeOfDay,
  latestRatePerSecond,
} from "../app/format.js";
import { nodeConnectivityStatus } from "../app/nodesView.js";
import { isRoutineEvent } from "../app/planeView.js";
import { useOperator } from "../app/OperatorContext.jsx";
import { pagePath, planePagePath } from "../app/routes.js";
import { OnboardingCard } from "../components/common.jsx";
import { delegationPhaseLabel, delegationTaskBadge, delegationTaskTitle } from "../delegation.js";
import {
  BUS_X,
  RECORDER_SIZE,
  annunciatorWindows,
  buildMimic,
  needleAngle,
  recorderPoints,
} from "../shield.js";

const LOGBOOK_FETCH_LIMIT = 120;
const LOGBOOK_LINES = 12;
const LOGBOOK_REFRESH_MS = 15_000;
const NODE_PLATE = { x: 20, width: 240, height: 56 };
const FEEDER_PLATE = { x: 600, width: 200, height: 36 };
const READOUT = { x: 820, width: 120, height: 36 };
const LAMP_COLOR = {
  "is-healthy": "var(--green)",
  "is-warning": "var(--lamp-amber)",
  "is-critical": "var(--lamp-red)",
  "is-booting": "var(--lamp-off)",
};
const LINE_COLOR = {
  llm: "var(--line-llm)",
  compute: "var(--line-training)",
  fault: "var(--lamp-red)",
  off: "var(--line-off)",
};

function percent(level) {
  return level === null || level === undefined ? "n/a" : `${Math.round(level * 100)}%`;
}

function Annunciator({ windows }) {
  return (
    <ol className="annunciator" aria-label="Alarm annunciator">
      {windows.map((item) => {
        const text = (
          <>
            <span>{item.label}</span>
            {item.detail ? <small>{item.detail}</small> : null}
          </>
        );
        return (
          <li key={item.key} className="annunciator-cell">
            {item.tone !== "off" ? (
              <Link
                className={`annunciator-window is-${item.tone}`}
                to={pagePath(item.page)}
                aria-label={`${item.label}: alarm${item.detail ? `, ${item.detail}` : ""}. Open ${item.page}`}
              >
                {text}
              </Link>
            ) : (
              <span className="annunciator-window" aria-label={`${item.label}: normal`}>
                {text}
              </span>
            )}
          </li>
        );
      })}
    </ol>
  );
}

function MimicDiagram({ mimic }) {
  return (
    // The diagram scrolls sideways on narrow screens; the keyboard can focus it to scroll.
    <div className="mimic-scroll" tabIndex={0} role="region" aria-label="Mimic diagram area">

      <svg
        className="mimic"
        viewBox={`0 0 ${mimic.width} ${mimic.height}`}
        role="group"
        aria-label="Mimic diagram: nodes, network bus, and planes"
      >
        <text x={NODE_PLATE.x} y={24} className="mimic-caption">NODES</text>
        <text x={BUS_X - 40} y={24} className="mimic-caption">NETWORK BUS</text>
        <text x={FEEDER_PLATE.x} y={24} className="mimic-caption">PLANES</text>
        <line
          className="mimic-bus"
          x1={BUS_X}
          x2={BUS_X}
          y1={mimic.busTop}
          y2={mimic.busBottom}
          strokeWidth="10"
          strokeLinecap="round"
        />
        {mimic.nodes.map((node) => {
          const tieY = node.y + NODE_PLATE.height / 2;
          return (
            <g key={node.name}>
              <line x1={NODE_PLATE.x + NODE_PLATE.width} x2={BUS_X} y1={tieY} y2={tieY} className="mimic-bus" strokeWidth="4" />
              <rect
                x={300}
                y={tieY - 9}
                width={18}
                height={18}
                className={node.status !== "is-critical" ? "mimic-breaker is-closed" : "mimic-breaker"}
              />
              <rect className="mimic-plate" x={NODE_PLATE.x} y={node.y} width={NODE_PLATE.width} height={NODE_PLATE.height} rx="3" />
              <circle cx={NODE_PLATE.x + 20} cy={node.y + 20} r="8" fill={LAMP_COLOR[node.status] || LAMP_COLOR["is-booting"]} />
              <text className="mimic-plate-text" x={NODE_PLATE.x + 36} y={node.y + 25} fontSize="17">
                {node.name}
              </text>
              <text className="mimic-plate-meta" x={NODE_PLATE.x + 36} y={node.y + 45} fontSize="13">
                {`${node.memoryKind} ${percent(node.memoryLevel)} · ${node.statusLabel}`}
              </text>
            </g>
          );
        })}
        {mimic.feeders.map((feeder) => {
          const y = feeder.y + FEEDER_PLATE.height / 2;
          return (
            <g key={feeder.name}>
              <line
                x1={BUS_X}
                x2={FEEDER_PLATE.x}
                y1={y}
                y2={y}
                stroke={LINE_COLOR[feeder.line]}
                strokeWidth="4"
                className={feeder.state === "live" ? "mimic-feeder is-live" : "mimic-feeder"}
              />
              <rect
                x={470}
                y={y - 9}
                width={18}
                height={18}
                className={feeder.state !== "off" ? "mimic-breaker is-closed" : "mimic-breaker"}
              />
              {/* Inside the SVG, React makes this an SVG link; Link adds the base path. */}
              <Link
                to={planePagePath(feeder.name)}
                aria-label={`Plane ${feeder.name}: ${feeder.readout}, ${feeder.mode}, nodes ${feeder.nodes.join(", ") || "none"}`}
              >
                <rect className="mimic-plate" x={FEEDER_PLATE.x} y={feeder.y} width={FEEDER_PLATE.width} height={FEEDER_PLATE.height} rx="3" />
                <text className="mimic-plate-text" x={FEEDER_PLATE.x + 12} y={feeder.y + 23} fontSize="15">
                  {feeder.name.length > 22 ? `${feeder.name.slice(0, 21)}…` : feeder.name}
                </text>
              </Link>
              <rect className="mimic-readout" x={READOUT.x} y={feeder.y} width={READOUT.width} height={READOUT.height} rx="2" />
              <text className="mimic-readout-text" x={READOUT.x + 10} y={feeder.y + 24} fontSize="15">
                {feeder.readout}
              </text>
              <text className="mimic-feeder-meta" x={FEEDER_PLATE.x} y={feeder.y + FEEDER_PLATE.height + 15} fontSize="12">
                {`${feeder.mode} · ${feeder.nodes.join(", ") || "no node"}`}
              </text>
            </g>
          );
        })}
      </svg>
    </div>
  );
}

function gaugeArc(from, to) {
  const point = (deg) => {
    const rad = ((deg - 90) * Math.PI) / 180;
    return `${(60 + 46 * Math.cos(rad)).toFixed(2)} ${(62 + 46 * Math.sin(rad)).toFixed(2)}`;
  };
  return `M ${point(from)} A 46 46 0 ${to - from > 180 ? 1 : 0} 1 ${point(to)}`;
}

// The red zone starts at the alarm level, if the controller gave one.
function Gauge({ label, level, alarmLevel, value, meta, onOpen }) {
  const alarmAngle = alarmLevel === undefined ? 120 : needleAngle(alarmLevel);
  return (
    <button className="gauge" type="button" onClick={onOpen} aria-label={`${label}: ${value}. Open chart`}>
      <svg viewBox="0 0 120 84" aria-hidden="true">
        <path d={gaugeArc(-120, alarmAngle)} stroke="var(--text)" strokeWidth="3" fill="none" />
        {alarmAngle < 120 ? (
          <path d={gaugeArc(alarmAngle, 120)} stroke="var(--lamp-red)" strokeWidth="7" fill="none" />
        ) : null}
        <line
          x1="60"
          y1="62"
          x2="60"
          y2="22"
          stroke="var(--lamp-red)"
          strokeWidth="2.5"
          transform={`rotate(${needleAngle(level)} 60 62)`}
          className="gauge-needle"
        />
        <circle cx="60" cy="62" r="5" fill="var(--plate)" />
        <text x="60" y="81" textAnchor="middle" fontSize="13" className="gauge-value">
          {value}
        </text>
      </svg>
      <span className="gauge-label">{label}</span>
      {meta ? <span className="gauge-meta">{meta}</span> : null}
    </button>
  );
}

function Recorder({ pens }) {
  const visible = pens.filter((pen) => pen.points);
  return (
    <div className="recorder">
      <div className="recorder-paper">
        <div className="recorder-holes" aria-hidden="true" />
        {visible.length === 0 ? (
          <p className="logbook-empty recorder-empty">No history yet. The pens start after two samples.</p>
        ) : (
          <svg
            viewBox={`0 0 ${RECORDER_SIZE.width} ${RECORDER_SIZE.height}`}
            preserveAspectRatio="none"
            role="img"
            aria-label={`Chart recorder: ${visible.map((pen) => pen.label).join(", ")}`}
          >
            {[0.25, 0.5, 0.75].map((step) => (
              <line
                key={step}
                x1="0"
                x2={RECORDER_SIZE.width}
                y1={RECORDER_SIZE.height * step}
                y2={RECORDER_SIZE.height * step}
                className="recorder-grid"
              />
            ))}
            {visible.map((pen) => (
              <polyline key={pen.key} points={pen.points} fill="none" stroke={pen.color} strokeWidth="2" vectorEffect="non-scaling-stroke" />
            ))}
          </svg>
        )}
        <div className="recorder-holes" aria-hidden="true" />
      </div>
      <ul className="recorder-legend">
        {pens.map((pen) => (
          <li key={pen.key}>
            <span className="recorder-swatch" style={{ background: pen.color }} aria-hidden="true" />
            <button type="button" onClick={pen.onOpen}>
              {pen.label}
            </button>{" "}
            <span className="recorder-value">{pen.value}</span>
          </li>
        ))}
      </ul>
    </div>
  );
}

function logbookKindClass(severity) {
  if (severity === "error") return "logbook-kind is-danger";
  if (severity === "warning") return "logbook-kind is-attention";
  return "logbook-kind";
}

// The fleet logbook: the last events of all planes and nodes. Routine host
// reports are not shown.
function Logbook() {
  const [lines, setLines] = useState([]);
  const [failed, setFailed] = useState(false);
  useEffect(() => {
    let active = true;
    const load = async () => {
      try {
        const payload = await fetchJson(queryPath("/api/v1/events", { limit: LOGBOOK_FETCH_LIMIT }));
        if (!active) return;
        const events = Array.isArray(payload?.events) ? payload.events : [];
        setLines(events.filter((event) => !isRoutineEvent(event)).slice(0, LOGBOOK_LINES));
        setFailed(false);
      } catch {
        if (active) setFailed(true);
      }
    };
    load();
    const timer = window.setInterval(load, LOGBOOK_REFRESH_MS);
    return () => {
      active = false;
      window.clearInterval(timer);
    };
  }, []);
  return (
    <section className="logbook" aria-labelledby="overview-logbook-title">
      <h3 className="logbook-title" id="overview-logbook-title">
        Logbook
      </h3>
      {failed ? <p className="logbook-empty">The event log is not available. The next try is in 15 seconds.</p> : null}
      {lines.length === 0 ? (
        failed ? null : <p className="logbook-empty">No entries. Routine host reports are not written here.</p>
      ) : (
        <ol className="logbook-lines">
          {lines.map((event) => (
            <li key={event.id} title={event.message || ""}>
              <span className="logbook-time">{formatTimeOfDay(event.created_at)}</span>{" "}
              <span className={logbookKindClass(event.severity)}>
                {event.category}.{event.event_type}
              </span>{" "}
              {[event.plane_name, event.node_name].filter(Boolean).join(" · ")}
              {event.plane_name || event.node_name ? " · " : ""}
              {event.message || ""}
            </li>
          ))}
        </ol>
      )}
    </section>
  );
}

// The fleet control board: the annunciator, the mimic diagram, the gauges,
// the chart recorder, and the logbook. The Planes and Nodes pages hold the
// full lists.
export function OverviewPage() {
  const {
    activeModelCount,
    activeModelJobs,
    activeTrainingJobCount,
    alarmLevels,
    apiError,
    dashboardHostItems,
    delegationEnabled,
    delegationTasks,
    globalObservationSummary: summary,
    knowledgeVaultNavClass,
    knowledgeVaultNavMeta,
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
    serverMemoryHistory,
    serverNetworkTxHistory,
    streamHealthy,
    telemetryHealthy,
  } = useOperator();
  const mimic = buildMimic(dashboardHostItems, planes, nodeConnectivityStatus);
  const windows = annunciatorWindows({
    apiError,
    streamsHealthy: Boolean(streamHealthy && telemetryHealthy),
    planes,
    hosts: dashboardHostItems,
    nodeStatus: nodeConnectivityStatus,
    maxGpuTemperatureC: summary.maxGpuTemperatureC,
    gpuTemperatureDeviceCount: summary.gpuTemperatureDeviceCount,
    activeModelJobs,
    activeTrainingJobs: activeTrainingJobCount,
    knowledgeClass: knowledgeVaultNavClass,
    alarmLevels,
  });
  const lit = windows.filter((item) => item.tone !== "off").length;
  const openMemoryChart = (kind) =>
    kind === "VRAM"
      ? openTelemetryChart("GPU VRAM used", serverGpuVramHistory, "Aggregate used GPU VRAM across observed hosts.", (value) => formatChartGigabytesFromMegabytes(value), "server.used_gpu_vram_mb")
      : openTelemetryChart("Memory used", serverMemoryHistory, "Aggregate used host memory over time.", (value) => formatChartGigabytesFromBytes(value), "server.used_memory_bytes");
  const temperatureAlarm = alarmLevels && alarmLevels.temperature_c / 100;
  const temperatureLevel = (value, count) => (count > 0 ? Number(value) / 100 : null);
  const pens = [
    {
      key: "cpu",
      label: "CPU load",
      color: "var(--blue)",
      history: serverCpuLoadHistory,
      value: summary.cpuLoadHostCount > 0 ? summary.totalCpuLoad1m.toFixed(2) : "n/a",
      onOpen: () => openTelemetryChart("CPU load", serverCpuLoadHistory, "Aggregate 1-minute CPU load across observed hosts.", (value) => Number(value).toFixed(2), "server.cpu_load_1m"),
    },
    {
      key: "memory",
      label: "Memory used",
      color: "var(--line-llm)",
      history: serverMemoryHistory,
      scaleMax: summary.totalMemoryBytes,
      value: `${formatDashboardBytesMbGb(summary.usedMemoryBytes)} of ${formatDashboardBytesMbGb(summary.totalMemoryBytes)}`,
      onOpen: () => openMemoryChart("RAM"),
    },
    {
      key: "vram",
      label: "GPU VRAM used",
      color: "var(--red)",
      history: serverGpuVramHistory,
      scaleMax: summary.totalGpuVramMb,
      value:
        summary.totalGpuVramMb > 0
          ? `${formatDashboardMegabytesMbGb(summary.usedGpuVramMb)} of ${formatDashboardMegabytesMbGb(summary.totalGpuVramMb)}`
          : "no GPU telemetry",
      onOpen: () => openMemoryChart("VRAM"),
    },
  ].map((pen) => ({ ...pen, points: recorderPoints(pen.history, pen.scaleMax) }));
  const counters = [
    {
      key: "network",
      label: "Network tx",
      value: formatBytesPerSecond(latestRatePerSecond(serverNetworkTxHistory)),
      meta: `${compactBytes(summary.networkTxBytes)} total`,
      onOpen: () => openTelemetryChart("Network transmitted bytes", serverNetworkTxHistory, "Aggregate transmitted network bytes across observed hosts.", (value) => compactBytes(value), "server.network_tx_bytes"),
    },
    {
      key: "disk",
      label: "Disk writes",
      value: formatBytesPerSecond(latestRatePerSecond(serverDiskWriteHistory)),
      meta: `${compactBytes(summary.diskWriteBytes)} total`,
      onOpen: () => openTelemetryChart("Disk written bytes", serverDiskWriteHistory, "Aggregate written disk bytes across observed hosts.", (value) => compactBytes(value), "server.disk_write_bytes"),
    },
  ];

  return (
    <section className="panel plane-overview shield-board" aria-labelledby="overview-title">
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

      <div className="shield-stack">
        <section className="shield-section" aria-labelledby="overview-alarms-title">
          <h3 className="shield-title" id="overview-alarms-title">
            Alarms
            <small>{lit === 0 ? "All windows dark: no alarms" : `${lit} window${lit === 1 ? "" : "s"} lit · select a window to open its page`}</small>
          </h3>
          <Annunciator windows={windows} />
        </section>

        {planes.length === 0 ? <OnboardingCard onCreatePlane={() => openPlaneEditor("new")} /> : null}

        <section className="shield-section" aria-labelledby="overview-mimic-title">
          <h3 className="shield-title" id="overview-mimic-title">
            Mimic diagram
            <small>{`${summary.healthyNodes} of ${dashboardHostItems.length} nodes healthy · ${runningPlaneCount} of ${planes.length} planes running`}</small>
          </h3>
          <p className="mimic-scroll-hint">Scroll the diagram sideways to see the planes.</p>
          <MimicDiagram mimic={mimic} />
          <ul className="mimic-legend">
            <li><span className="legend-breaker is-closed" aria-hidden="true" /> breaker closed: plane on</li>
            <li><span className="legend-breaker" aria-hidden="true" /> breaker open: plane off</li>
            <li><span className="legend-line" style={{ background: "var(--line-llm)" }} aria-hidden="true" /> LLM plane</li>
            <li><span className="legend-line" style={{ background: "var(--line-training)" }} aria-hidden="true" /> compute plane</li>
            <li><span className="legend-line" style={{ background: "var(--lamp-red)" }} aria-hidden="true" /> fault</li>
            <li>Moving dashes: the plane serves</li>
          </ul>
        </section>

        <div className="shield-columns">
          <section className="shield-section" aria-labelledby="overview-gauges-title">
            <h3 className="shield-title" id="overview-gauges-title">
              Gauges{" "}
              <small>
                {alarmLevels
                  ? `Red zone: memory from ${percent(alarmLevels.memory_fraction)}, temperature from ${formatTemperature(alarmLevels.temperature_c)}; `
                  : ""}
                temperature scale 0–100 °C
              </small>
            </h3>
            <div className="gauge-row">
              {mimic.nodes.map((node) => (
                <Gauge
                  key={node.name}
                  label={node.name}
                  level={node.memoryLevel}
                  alarmLevel={alarmLevels?.memory_fraction}
                  value={percent(node.memoryLevel)}
                  meta={`${node.memoryKind} used`}
                  onOpen={() => openMemoryChart(node.memoryKind)}
                />
              ))}
              <Gauge
                label="CPU temp"
                level={temperatureLevel(summary.maxCpuTemperatureC, summary.cpuTemperatureHostCount)}
                alarmLevel={temperatureAlarm}
                value={summary.cpuTemperatureHostCount > 0 ? formatTemperature(summary.maxCpuTemperatureC) : "n/a"}
                meta={`${summary.cpuTemperatureHostCount} hosts reporting`}
                onOpen={() => openTelemetryChart("CPU temperature", serverCpuTempHistory, "Highest reported CPU temperature across observed hosts.", (value) => formatTemperature(value), "server.max_cpu_temp_c")}
              />
              <Gauge
                label="GPU temp"
                level={temperatureLevel(summary.maxGpuTemperatureC, summary.gpuTemperatureDeviceCount)}
                alarmLevel={temperatureAlarm}
                value={summary.gpuTemperatureDeviceCount > 0 ? formatTemperature(summary.maxGpuTemperatureC) : "n/a"}
                meta={`${summary.gpuTemperatureDeviceCount} GPUs reporting`}
                onOpen={() => openTelemetryChart("GPU temperature", serverGpuTempHistory, "Highest reported GPU temperature across observed devices.", (value) => formatTemperature(value), "server.max_gpu_temp_c")}
              />
            </div>
            <div className="counter-row">
              {counters.map((counter) => (
                <button key={counter.key} type="button" className="counter" onClick={counter.onOpen} aria-label={`${counter.label}: ${counter.value}. Open chart`}>
                  <span className="counter-label">{counter.label}</span>
                  <span className="counter-value">{counter.value}</span>
                  <span className="counter-meta">{counter.meta}</span>
                </button>
              ))}
              <Link className="counter" to={pagePath("models")}>
                <span className="counter-label">Models</span>
                <span className="counter-value">{activeModelCount}</span>
                <span className="counter-meta">{activeModelJobs > 0 ? `${activeModelJobs} active jobs` : "in library"}</span>
              </Link>
              <Link className="counter" to={pagePath("knowledge")}>
                <span className="counter-label">Knowledge</span>
                {/* The status has no record count, and the graph loads only on
                    the Knowledge page: show the state of the vault. */}
                <span className="counter-value">{knowledgeVaultStatusText}</span>
                <span className="counter-meta">{knowledgeVaultNavMeta}</span>
              </Link>
            </div>
          </section>

          <section className="shield-section" aria-labelledby="overview-recorder-title">
            <h3 className="shield-title" id="overview-recorder-title">
              Chart recorder <small>Memory and VRAM: 0 to the total; CPU load: 0 to the highest load</small>
            </h3>
            <Recorder pens={pens} />
          </section>
        </div>

        <Logbook />

        {delegationEnabled ? (
          <section className="shield-section delegated-tasks-panel" aria-labelledby="overview-delegated-title">
            <h3 className="shield-title" id="overview-delegated-title">
              Delegated tasks <small>Remote executors are marked on each line</small>
            </h3>
            {!delegationTasks || delegationTasks.length === 0 ? (
              <p className="logbook-empty">No delegated tasks yet.</p>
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
                    <div className="delegated-task-row" role="listitem" key={taskItem.id}>
                      <span className="delegated-task-id" title={delegationTaskTitle(taskItem)}>
                        {delegationTaskTitle(taskItem)}
                      </span>
                      <span className="delegated-task-operation">{taskItem.operation || "task"}</span>
                      <span className={badge.className} title={badgeTitle}>
                        {badge.label}
                      </span>
                      <span className="delegated-task-phase">{delegationPhaseLabel(taskItem.phase)}</span>
                    </div>
                  );
                })}
              </div>
            )}
          </section>
        ) : null}
      </div>
    </section>
  );
}
