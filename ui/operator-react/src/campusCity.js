// Geometry and order of the campus city view (variant A: avenues). A street
// is a district, a building is a plane, a power plant is a node pool.
import { sortPlanes, statusRank, worstStatus } from "./campus.js";

const BUSY_STATUSES = new Set(["slow", "updating", "starting"]);

// "stable": a plane keeps its place (name order). "needs": worst first.
export function streetPlanes(planes, order = "stable") {
  return sortPlanes(planes, order === "needs" ? "worst" : "name");
}

export function sortDistricts(districts, order = "worst") {
  const byName = (left, right) => left.name.localeCompare(right.name);
  if (order === "stable") return [...districts].sort(byName);
  return [...districts].sort(
    (left, right) => statusRank(worstStatus(left.statuses)) - statusRank(worstStatus(right.statuses)) || byName(left, right),
  );
}

// Plants with offline servers first, then hot plants, then by name.
export function sortPlants(plants) {
  return [...plants].sort(
    (left, right) =>
      (Number(right.offline_nodes) || 0) - (Number(left.offline_nodes) || 0) ||
      (Number(right.hot_nodes) || 0) - (Number(left.hot_nodes) || 0) ||
      left.name.localeCompare(right.name),
  );
}

export function plantTone(plant) {
  if (Number(plant?.offline_nodes) > 0) return "is-critical";
  if (Number(plant?.hot_nodes) > 0) return "is-warning";
  return Number(plant?.node_count) > 0 ? "is-healthy" : "is-booting";
}

export function groupByDistrict(planes) {
  const groups = new Map();
  for (const plane of planes) {
    const list = groups.get(plane.district);
    if (list) list.push(plane);
    else groups.set(plane.district, [plane]);
  }
  return groups;
}

// Height of a building: the agent count on a log scale, at most `max`.
export function buildingHeight(agents, scale, max) {
  return Math.min(max, 5 + Math.log2((Number(agents) || 0) + 1) * scale);
}

// The marker on the roof: red for an alarm, orange for slow, updating or
// starting. The paper of "needs me" is a separate marker.
export function buildingMark(plane) {
  if (plane.status === "alarm") return "alarm";
  return BUSY_STATUSES.has(plane.status) ? "slow" : "";
}

export function needsOperator(plane) {
  return Number(plane.needs) > 0 || plane.status === "alarm" || BUSY_STATUSES.has(plane.status);
}

// Lamps of a district plate: alarm, slow (with updating and starting), needs, stopped.
export function districtLamps(district) {
  const statuses = district?.statuses || {};
  const count = (key) => Number(statuses[key]) || 0;
  return {
    alarm: count("alarm"),
    slow: count("slow") + count("updating") + count("starting"),
    needs: Number(district?.needs) || 0,
    stopped: count("stopped"),
  };
}

// The front row of a district: the planes that need the operator (worst
// first, at most `needCount`), then the largest. The row keeps the order of
// `planes` (the street order).
export function foregroundPlanes(planes, count = 10, needCount = 8) {
  const need = sortPlanes(planes.filter(needsOperator), "worst").slice(0, Math.min(needCount, count));
  const chosen = new Set(need);
  const rest = planes
    .filter((plane) => !chosen.has(plane))
    .sort((left, right) => (Number(right.office?.agents) || 0) - (Number(left.office?.agents) || 0) || left.name.localeCompare(right.name))
    .slice(0, count - need.length);
  const picked = new Set([...need, ...rest]);
  return planes.filter((plane) => picked.has(plane));
}

// The name of a plane on its tower: without the district prefix, which is
// the same for all towers of the street ("demoapp-ai-chat-1" in DemoApp AI = "chat-1").
export function shortName(plane) {
  const prefix = `${String(plane.district || "").toLowerCase().replace(/[^a-z0-9]+/g, "-")}-`;
  return prefix.length > 1 && plane.name.startsWith(prefix) && plane.name.length > prefix.length
    ? plane.name.slice(prefix.length)
    : plane.name;
}

export function towerFloors(agents) {
  return Math.min(12, 2 + Math.round(Math.log2((Number(agents) || 0) + 1) * 0.85));
}

// A stable random sequence for a name, so the lit windows do not jump.
export function seededRandom(text) {
  let seed = 2166136261;
  for (const char of String(text)) seed = Math.imul(seed ^ char.charCodeAt(0), 16777619);
  return () => {
    seed = (seed + 0x6d2b79f5) | 0;
    let value = Math.imul(seed ^ (seed >>> 15), 1 | seed);
    value = (value + Math.imul(value ^ (value >>> 7), 61 | value)) ^ value;
    return ((value ^ (value >>> 14)) >>> 0) / 4294967296;
  };
}

export function litWindows(name, count, share) {
  const next = seededRandom(name);
  return Array.from({ length: count }, () => next() < share);
}

export function nodeLoad(node) {
  const gpus = node?.gpus || [];
  if (gpus.length === 0) return 0;
  return gpus.reduce((total, gpu) => total + (Number(gpu.utilization_pct) || 0), 0) / gpus.length / 100;
}

export function nodeTone(node) {
  if (node.offline) return "is-offline";
  if (node.hot) return "is-hot";
  const load = nodeLoad(node);
  if (load >= 0.85) return "is-full";
  if (load >= 0.5) return "is-busy";
  return load >= 0.15 ? "is-light" : "is-idle";
}

// Servers of a plant for its hall: offline and hot first, then by load.
export function plantCells(plant, max = 40) {
  const rank = (node) => (node.offline ? 0 : node.hot ? 1 : 2);
  const nodes = [...(plant?.nodes || [])].sort(
    (left, right) => rank(left) - rank(right) || nodeLoad(right) - nodeLoad(left) || left.name.localeCompare(right.name),
  );
  return { cells: nodes.slice(0, max), hidden: Math.max(0, nodes.length - max) };
}

// The people on the sidewalk of a street: at least one, more when more agents work.
export function walkerCount(share, max) {
  return Math.max(1, Math.min(max, 1 + Math.round((Number(share) || 0) * (max - 1))));
}

// The heat of a power plant: hot when a server is hot or offline; load from 0 to 1.
export function plantHeat(plant) {
  return {
    hot: Number(plant?.hot_nodes) > 0 || Number(plant?.offline_nodes) > 0,
    load: (Number(plant?.load_pct) || 0) / 100,
  };
}
