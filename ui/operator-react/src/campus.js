// Data logic of the campus view: the copy of GET /api/v1/campus, the order and
// the filters of the planes, the inbox groups and the window of the long list.

export const CAMPUS_REFRESH_MS = 5000;
export const OTHER_DISTRICT = "Other";

// Statuses from the worst to the best. The campus API gives one to each plane.
export const STATUS_ORDER = ["alarm", "updating", "starting", "slow", "ok", "stopped", "deleting", "unknown"];

export const STATUS_LABELS = {
  alarm: "Alarm",
  updating: "Updating",
  starting: "Starting",
  slow: "Slow",
  ok: "OK",
  stopped: "Stopped",
  deleting: "Deleting",
  unknown: "Unknown",
};

export function emptyCampus() {
  return { loaded: false, epoch: "", revision: 0, totals: {}, districts: {}, plants: {}, planes: {} };
}

export function campusApiPath(campus) {
  if (!campus?.loaded || !campus.epoch) {
    return "/api/v1/campus";
  }
  const query = new URLSearchParams({ epoch: campus.epoch, since: String(campus.revision) });
  return `/api/v1/campus?${query}`;
}

function byName(items = []) {
  return Object.fromEntries(items.map((item) => [item.name, item]));
}

function applyChanges(current, changed = [], removed = []) {
  // No change keeps the same map, so the views of unchanged entries can skip work.
  if (changed.length === 0 && removed.length === 0) return current;
  const next = { ...current };
  for (const item of changed) {
    next[item.name] = item;
  }
  for (const name of removed) {
    delete next[name];
  }
  return next;
}

// Applies one answer of the campus API: a full answer replaces the copy, a
// delta changes and removes only its entries.
export function mergeCampus(campus, payload) {
  const removed = payload?.removed || {};
  const full = Boolean(payload?.full) || !campus?.loaded || campus.epoch !== payload?.epoch;
  return {
    loaded: true,
    epoch: payload?.epoch || "",
    revision: Number(payload?.revision) || 0,
    totals: payload?.totals || {},
    districts: full ? byName(payload?.districts) : applyChanges(campus.districts, payload?.districts, removed.districts),
    plants: full ? byName(payload?.plants) : applyChanges(campus.plants, payload?.plants, removed.plants),
    planes: full ? byName(payload?.planes) : applyChanges(campus.planes, payload?.planes, removed.planes),
  };
}

export function statusRank(status) {
  const index = STATUS_ORDER.indexOf(status);
  return index < 0 ? STATUS_ORDER.length : index;
}

// The worst status of a status count map ({ok: 3, alarm: 1} gives "alarm").
export function worstStatus(statuses = {}) {
  return STATUS_ORDER.find((status) => Number(statuses[status]) > 0) || "unknown";
}

export function statusTone(status) {
  if (status === "alarm") return "is-critical";
  if (status === "slow" || status === "updating" || status === "starting") return "is-warning";
  if (status === "ok") return "is-healthy";
  return "is-booting";
}

// "worst": status, then the items that need the operator, then the name.
// "name": a stable order by name.
export function sortPlanes(planes, order = "worst") {
  const items = [...planes];
  if (order === "name") {
    return items.sort((left, right) => left.name.localeCompare(right.name));
  }
  return items.sort(
    (left, right) =>
      statusRank(left.status) - statusRank(right.status) ||
      (Number(right.needs) || 0) - (Number(left.needs) || 0) ||
      left.name.localeCompare(right.name),
  );
}

// Filter text: "district:<name>", "plant:<name>", "status:<status>", "needs"
// and free words that must be in the plane name. Values with spaces use quotes.
export function parseFilter(text = "") {
  const filter = { district: "", plant: "", status: "", needs: false, words: [] };
  const tokens = String(text).match(/(\w+:"[^"]*"|\w+:\S+|"[^"]*"|\S+)/g) || [];
  for (const token of tokens) {
    const match = /^(district|plant|status):(.*)$/.exec(token);
    const value = match ? match[2].replace(/^"|"$/g, "") : "";
    if (match) {
      filter[match[1]] = value;
    } else if (token === "needs") {
      filter.needs = true;
    } else {
      filter.words.push(token.replace(/^"|"$/g, "").toLowerCase());
    }
  }
  return filter;
}

export function filterToken(key, value) {
  return /\s/.test(value) ? `${key}:"${value}"` : `${key}:${value}`;
}

export function filterPlanes(planes, filter) {
  return planes.filter(
    (plane) =>
      (!filter.district || plane.district === filter.district) &&
      (!filter.plant || (plane.plants || []).includes(filter.plant)) &&
      (!filter.status || plane.status === filter.status) &&
      (!filter.needs || Number(plane.needs) > 0) &&
      filter.words.every((word) => plane.name.toLowerCase().includes(word)),
  );
}

// The lamps of the site annunciator. A lamp is lit when its count is above 0.
export function annunciatorLamps(totals = {}) {
  const statuses = totals.statuses || {};
  const count = (value) => Number(value) || 0;
  return [
    { key: "alarm", label: "Alarm", count: count(statuses.alarm), tone: "is-red", filter: "status:alarm" },
    { key: "offline", label: "Offline nodes", count: count(totals.offline_nodes), tone: "is-red", filter: "status:alarm" },
    { key: "needs", label: "Needs me", count: count(totals.needs), tone: "is-amber", filter: "needs" },
    { key: "slow", label: "Slow", count: count(statuses.slow), tone: "is-amber", filter: "status:slow" },
    { key: "hot", label: "Hot nodes", count: count(totals.hot_nodes), tone: "is-amber", filter: "status:slow" },
    { key: "updating", label: "Updating", count: count(statuses.updating), tone: "is-amber", filter: "status:updating" },
    { key: "starting", label: "Starting", count: count(statuses.starting), tone: "is-amber", filter: "status:starting" },
    { key: "stopped", label: "Stopped", count: count(statuses.stopped), tone: "", filter: "status:stopped" },
  ];
}

// Planes that need the operator, grouped by district, the largest group first.
export function inboxGroups(planes) {
  const groups = new Map();
  for (const plane of planes) {
    if (!(Number(plane.needs) > 0)) continue;
    const group = groups.get(plane.district) || { district: plane.district, needs: 0, approvals: 0, questions: 0, planes: [] };
    group.needs += Number(plane.needs) || 0;
    group.approvals += Number(plane.office?.pending_approvals) || 0;
    group.questions += Number(plane.office?.open_questions) || 0;
    group.planes.push(plane);
    groups.set(plane.district, group);
  }
  return [...groups.values()]
    .map((group) => ({ ...group, planes: sortPlanes(group.planes, "worst") }))
    .sort((left, right) => right.needs - left.needs || left.district.localeCompare(right.district));
}

// The rows of a long list that the view draws: the visible rows and a few more.
export function visibleWindow(scrollTop, viewportHeight, rowHeight, count, overscan = 8) {
  const first = Math.max(0, Math.floor(scrollTop / rowHeight) - overscan);
  const last = Math.min(count, Math.ceil((scrollTop + viewportHeight) / rowHeight) + overscan);
  return { first, last: Math.max(first, last) };
}

// "plane:alpha" -> {kind: "plane", name: "alpha"}.
export function parseSelection(value = "") {
  const match = /^(plane|plant|district):(.+)$/.exec(String(value || ""));
  return match ? { kind: match[1], name: match[2] } : null;
}

export function campusPagePath(district = "") {
  return district ? `/campus/districts/${encodeURIComponent(district)}` : "/campus";
}

export function workingShare(entry) {
  const agents = Number(entry?.agents) || 0;
  return agents > 0 ? Math.min(1, (Number(entry?.working) || 0) / agents) : 0;
}

export function compactCount(value) {
  const number = Number(value) || 0;
  if (number >= 10000) return `${Math.round(number / 1000)}k`;
  if (number >= 1000) return `${(number / 1000).toFixed(1)}k`;
  return String(number);
}
