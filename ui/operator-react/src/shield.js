// View model of the control board on the Overview page: the mimic diagram
// (nodes, the bus, and plane feeders), the annunciator windows, the dial
// gauges, and the pens of the chart recorder.

export const MIMIC_WIDTH = 960;
export const BUS_X = 360;
const TOP = 60;
const NODE_ROW = 96;
const FEEDER_ROW = 64;
const BOTTOM = 40;
const GAUGE_SWEEP = 240;
const RECORDER_WIDTH = 420;
const RECORDER_HEIGHT = 200;
const RECORDER_PAD = 12;

// The names of the planes that run on each node. A host observation names
// its own plane and the instances of all planes on the node.
export function planesByNode(observations = []) {
  const result = new Map();
  for (const observation of observations) {
    const node = String(observation?.node_name || "").trim();
    if (!node) continue;
    const names = result.get(node) || new Set();
    if (observation.plane_name) names.add(observation.plane_name);
    for (const instance of observation?.observed_state?.instances || []) {
      if (instance?.plane_name) names.add(instance.plane_name);
    }
    for (const runtime of observation?.instance_runtimes?.items || []) {
      if (runtime?.plane_name) names.add(runtime.plane_name);
    }
    result.set(node, names);
  }
  return result;
}

function ratio(used, total) {
  const value = Number(used || 0) / Number(total || 0);
  return Number.isFinite(value) ? Math.min(Math.max(value, 0), 1) : null;
}

// The memory level of a node: GPU memory on a GPU node, else host memory.
export function nodeMemoryLevel(host) {
  const gpu = host?.gpu_telemetry?.summary || {};
  if (Number(gpu.total_vram_mb || 0) > 0) {
    return { kind: "VRAM", level: ratio(gpu.used_vram_mb, gpu.total_vram_mb), gpu: true };
  }
  const cpu = host?.cpu_telemetry?.summary || {};
  return { kind: "RAM", level: ratio(cpu.used_memory_bytes, cpu.total_memory_bytes), gpu: false };
}

export function feederState(plane) {
  const state = String(plane?.state || "").toLowerCase();
  if (state === "failed" || Number(plane?.failed_assignments || 0) > 0) return "fault";
  if (state === "running") return plane?.staged_update ? "update" : "live";
  if (state === "starting" || state === "stopping") return "switching";
  return "off";
}

const READOUT = { fault: "FAULT", update: "UPDATE", live: "RUN", switching: "SWITCH", off: "OFF" };
const UNKNOWN_NODE = { indicatorClass: "is-booting", label: "unknown" };

// Positions of the nodes on the left, the bus in the middle, and the plane
// feeders on the right. nodeStatus(host) gives { indicatorClass, label }, as
// nodeConnectivityStatus does.
export function buildMimic(hosts = [], planes = [], nodeStatus = () => UNKNOWN_NODE) {
  const byNode = planesByNode(hosts);
  const nodesOfPlane = new Map();
  for (const [node, names] of byNode) {
    for (const name of names) {
      nodesOfPlane.set(name, [...(nodesOfPlane.get(name) || []), node]);
    }
  }
  const height = Math.max(hosts.length * NODE_ROW, planes.length * FEEDER_ROW, NODE_ROW) + TOP + BOTTOM;
  const nodes = hosts.map((host, index) => {
    const memory = nodeMemoryLevel(host);
    const status = nodeStatus(host);
    return {
      name: host.node_name,
      y: TOP + index * NODE_ROW + NODE_ROW / 2 - 14,
      status: status.indicatorClass,
      statusLabel: status.label,
      memoryKind: memory.kind,
      memoryLevel: memory.level,
      gpu: memory.gpu,
    };
  });
  const feeders = planes.map((plane, index) => {
    const name = plane.name || plane.plane_name;
    const state = feederState(plane);
    return {
      name,
      y: TOP + index * FEEDER_ROW + 16,
      state,
      readout: READOUT[state],
      mode: plane.plane_mode || "compute",
      line: state === "fault" ? "fault" : state === "off" ? "off" : plane.plane_mode === "llm" ? "llm" : "compute",
      nodes: (nodesOfPlane.get(name) || []).sort(),
      instances: plane.instance_count ?? 0,
    };
  });
  return { width: MIMIC_WIDTH, height, busTop: TOP - 20, busBottom: height - BOTTOM + 10, nodes, feeders };
}

// The angle of a gauge needle: -120 degrees at 0 and +120 degrees at 1.
export function needleAngle(level) {
  const value = Number.isFinite(level) ? Math.min(Math.max(level, 0), 1) : 0;
  return -GAUGE_SWEEP / 2 + GAUGE_SWEEP * value;
}

// The points of one recorder pen. Each pen has its own scale from 0 to
// `scaleMax` (for example the total memory), so pens of different units fit
// the same paper. A value above `scaleMax` extends the scale, so the pen
// stays on the paper. Without `scaleMax` the scale goes to the largest value.
export function recorderPoints(history = [], scaleMax = 0) {
  const values = history.map((item) => Number(item?.value)).filter(Number.isFinite);
  if (values.length < 2) return "";
  const max = Math.max(Number(scaleMax) || 0, ...values) || 1;
  const step = (RECORDER_WIDTH - RECORDER_PAD * 2) / (values.length - 1);
  const span = RECORDER_HEIGHT - RECORDER_PAD * 2;
  return values
    .map((value, index) => {
      const x = RECORDER_PAD + index * step;
      const y = RECORDER_HEIGHT - RECORDER_PAD - (value / max) * span;
      return `${x.toFixed(1)},${y.toFixed(1)}`;
    })
    .join(" ");
}

export const RECORDER_SIZE = { width: RECORDER_WIDTH, height: RECORDER_HEIGHT };

// The fixed windows of the annunciator. A window lights amber or red when its
// condition is true. `page` is the page that explains the alarm. The
// controller gives `alarmLevels`; without them, no level gives an alarm.
export function annunciatorWindows(input) {
  const {
    apiError = "",
    streamsHealthy = true,
    planes = [],
    hosts = [],
    nodeStatus = () => UNKNOWN_NODE,
    maxGpuTemperatureC = 0,
    gpuTemperatureDeviceCount = 0,
    activeModelJobs = 0,
    activeTrainingJobs = 0,
    knowledgeClass = "",
    alarmLevels = null,
  } = input || {};
  const faults = planes.filter((plane) => feederState(plane) === "fault");
  const updates = planes.filter((plane) => feederState(plane) === "update");
  const down = hosts.filter((host) => nodeStatus(host).indicatorClass === "is-critical");
  const fullMemory = hosts
    .map((host) => ({ name: host.node_name, ...nodeMemoryLevel(host) }))
    .filter((item) => alarmLevels && item.level !== null && item.level >= alarmLevels.memory_fraction);
  const hot =
    Boolean(alarmLevels) && gpuTemperatureDeviceCount > 0 && maxGpuTemperatureC >= alarmLevels.temperature_c;
  return [
    { key: "api", label: "Controller API", detail: apiError ? "no answer" : "", tone: apiError ? "red" : "off", page: "overview" },
    { key: "streams", label: "Event streams", detail: streamsHealthy ? "" : "reconnecting", tone: streamsHealthy ? "off" : "amber", page: "overview" },
    { key: "plane-fault", label: "Plane fault", detail: faults.map((plane) => plane.name).join(", "), tone: faults.length ? "red" : "off", page: "planes" },
    { key: "update", label: "Update staged", detail: updates.map((plane) => plane.name).join(", "), tone: updates.length ? "amber" : "off", page: "planes" },
    { key: "node-down", label: "Node down", detail: down.map((host) => host.node_name).join(", "), tone: down.length ? "red" : "off", page: "nodes" },
    { key: "memory", label: "Memory full", detail: fullMemory.map((item) => `${item.name} ${Math.round(item.level * 100)}%`).join(", "), tone: fullMemory.length ? "amber" : "off", page: "nodes" },
    { key: "gpu-hot", label: "GPU hot", detail: hot ? `${Math.round(maxGpuTemperatureC)} °C` : "", tone: hot ? "amber" : "off", page: "nodes" },
    { key: "models", label: "Model jobs", detail: activeModelJobs ? String(activeModelJobs) : "", tone: activeModelJobs ? "amber" : "off", page: "models" },
    { key: "training", label: "Training", detail: activeTrainingJobs ? `${activeTrainingJobs} active` : "", tone: activeTrainingJobs ? "amber" : "off", page: "training" },
    { key: "knowledge", label: "Knowledge Vault", detail: knowledgeClass === "is-critical" ? "fault" : "", tone: knowledgeClass === "is-critical" ? "red" : "off", page: "knowledge" },
  ];
}
