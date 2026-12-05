// View model of the plane agent office: a building section with floors, a
// stair shaft on the left, and one shared Rest room for all free agents. It
// gives the place of each person, the walking route between two places,
// message flights, the office alarms, and the shared log.

export const OFFICE_VIEW_WIDTH = 820;
export const REST_ROOM_ID = "rest";
export const BUILDING_LEFT = 40;
export const SHAFT_RIGHT = 130;
export const BUILDING_RIGHT = 780;
export const ROOF_HEIGHT = 56;
export const FLOOR_HEIGHT = 120;
const BASEMENT_GAP = 30;
const ROOMS_PER_FLOOR = 4;
const TOP_FLOOR_OFFICES = 2;
const STAIR_X = [120, 50];
const SLOT = 34;
const FIGURE_MIDDLE = 26;
export const OFFICE_LOG_LIMIT = 200;

export function officeApiPath(planeName, suffix = "") {
  const base = `/api/v1/planes/${encodeURIComponent(planeName)}/office`;
  return suffix ? `${base}/${suffix}` : base;
}

function chunk(items, size) {
  const result = [];
  for (let index = 0; index < items.length; index += size) {
    result.push(items.slice(index, index + size));
  }
  return result;
}

// The office keeps one room for each agent ("agent:<id>"). The view shows all
// of them as the one shared Rest room.
export function isAgentRoom(id) {
  return String(id || "").startsWith("agent:");
}

// The floors from the top: the Rest room and the management rooms, the
// modules, the plane rooms, and the Infer machine hall in the basement.
export function buildOfficeLayout(rooms = []) {
  const rest = { id: REST_ROOM_ID, name: "Rest room", kind: "rest", weight: 2 };
  const offices = rooms.filter((room) => room.kind === "office");
  const infer = rooms.filter((room) => room.id === "infer");
  const modules = rooms.filter((room) => room.kind === "module" && room.id !== "infer");
  const planeRooms = rooms.filter((room) => room.kind === "plane");
  const floors = [
    { name: "Management", rooms: [rest, ...offices.slice(0, TOP_FLOOR_OFFICES)] },
    ...chunk([...offices.slice(TOP_FLOOR_OFFICES), ...modules], ROOMS_PER_FLOOR).map((items) => ({ name: "Modules", rooms: items })),
    ...chunk(planeRooms, ROOMS_PER_FLOOR).map((items) => ({ name: "Plane rooms", rooms: items })),
    ...(infer.length ? [{ name: "Machine hall", rooms: infer, basement: true }] : []),
  ];

  const roomsWidth = BUILDING_RIGHT - SHAFT_RIGHT;
  const placed = floors.map((floor, index) => {
    const y = ROOF_HEIGHT + index * FLOOR_HEIGHT + (floor.basement ? BASEMENT_GAP : 0);
    const totalWeight = floor.rooms.reduce((sum, room) => sum + (room.weight || 1), 0);
    let x = SHAFT_RIGHT;
    return {
      index,
      name: floor.name,
      basement: Boolean(floor.basement),
      y,
      height: FLOOR_HEIGHT,
      level: y + FLOOR_HEIGHT - 4,
      stairX: STAIR_X[index % 2],
      rooms: floor.rooms.map((room) => {
        const width = (roomsWidth * (room.weight || 1)) / totalWeight;
        const placedRoom = { id: room.id, name: room.name, kind: room.kind, floor: index, x, y, width, height: FLOOR_HEIGHT };
        x += width;
        return placedRoom;
      }),
    };
  });
  const roomsById = Object.fromEntries(placed.flatMap((floor) => floor.rooms).map((room) => [room.id, room]));
  for (const room of rooms) {
    if (isAgentRoom(room.id)) roomsById[room.id] = roomsById[REST_ROOM_ID];
  }
  const last = placed[placed.length - 1];
  return { floors: placed, roomsById, width: OFFICE_VIEW_WIDTH, height: last.y + FLOOR_HEIGHT + 8 };
}

// The zigzag steps of the stair flight from one floor down to the next.
export function stairFlights(layout) {
  return layout.floors.slice(1).map((floor, index) => {
    const upper = layout.floors[index];
    const steps = 7;
    const dx = (floor.stairX - upper.stairX) / steps;
    const dy = (floor.level - upper.level) / steps;
    let x = upper.stairX;
    let y = upper.level;
    let d = `M ${x} ${y}`;
    for (let step = 0; step < steps; step += 1) {
      y += dy;
      d += ` V ${y.toFixed(1)}`;
      x += dx;
      d += ` H ${x.toFixed(1)}`;
    }
    return { key: floor.name + floor.index, d, rail: `M ${upper.stairX} ${upper.level - 22} L ${floor.stairX} ${floor.level - 22}` };
  });
}

// Positions of the orchestrator and of each agent: the feet of the figure on
// the floor of its room. A person in an unknown room waits in the Rest room.
export function placePeople(layout, agents = [], orchestrator = {}) {
  const fallback = layout.roomsById[REST_ROOM_ID];
  const people = [{ id: "orchestrator", room: orchestrator.room || "orchestrator" }, ...agents];
  const byRoom = new Map();
  for (const person of people) {
    const room = layout.roomsById[person.room] || fallback;
    byRoom.set(room.id, [...(byRoom.get(room.id) || []), person.id]);
  }
  const positions = {};
  for (const [roomId, ids] of byRoom) {
    const room = layout.roomsById[roomId];
    const floor = layout.floors[room.floor];
    const spacing = Math.min(SLOT, (room.width - 44) / Math.max(ids.length - 1, 1));
    ids.forEach((id, index) => {
      positions[id] = { x: room.x + 26 + index * spacing, y: floor.level, floor: room.floor, room: room.id };
    });
  }
  return positions;
}

// The walking route between two places: along the floor to the stair door,
// down or up the stair flights, and along the next floor.
export function officeRoute(layout, from, to) {
  const points = [[from.x, layout.floors[from.floor].level]];
  if (from.floor !== to.floor) {
    points.push([SHAFT_RIGHT, layout.floors[from.floor].level]);
    const step = to.floor > from.floor ? 1 : -1;
    for (let index = from.floor; ; index += step) {
      points.push([layout.floors[index].stairX, layout.floors[index].level]);
      if (index === to.floor) break;
    }
    points.push([SHAFT_RIGHT, layout.floors[to.floor].level]);
  }
  points.push([to.x, layout.floors[to.floor].level]);
  return points;
}

export function routeLength(points) {
  let total = 0;
  for (let index = 1; index < points.length; index += 1) {
    total += Math.hypot(points[index][0] - points[index - 1][0], points[index][1] - points[index - 1][1]);
  }
  return total;
}

// The point at `distance` along the route. `stairs` is true on a stair flight.
export function pointAlong(points, distance) {
  let left = Math.max(distance, 0);
  for (let index = 1; index < points.length; index += 1) {
    const [x0, y0] = points[index - 1];
    const [x1, y1] = points[index];
    const length = Math.hypot(x1 - x0, y1 - y0);
    if (left <= length) {
      const part = length ? left / length : 1;
      return { x: x0 + (x1 - x0) * part, y: y0 + (y1 - y0) * part, done: false, stairs: y0 !== y1 };
    }
    left -= length;
  }
  const [x, y] = points[points.length - 1];
  return { x, y, done: true, stairs: false };
}

// The point that a message goes from or to: the middle of a figure. A role
// name means the first agent with that role; the user is in the orchestrator
// office (one identity).
export function messageEndpoint(name, positions, agents = [], layout) {
  const middle = (position) => ({ x: position.x, y: position.y - FIGURE_MIDDLE });
  if (positions[name]) return middle(positions[name]);
  if (name === "user" && positions.orchestrator) return middle(positions.orchestrator);
  const agent = agents.find((item) => item.role === name);
  if (agent && positions[agent.id]) return middle(positions[agent.id]);
  const board = layout.roomsById["task-board"];
  return board ? { x: board.x + board.width / 2, y: board.y + board.height / 2 } : null;
}

// One message flight for each message event that has both ends.
export function messageFlights(events, positions, agents, layout) {
  return events
    .filter((event) => event.kind === "message")
    .map((event) => {
      const from = messageEndpoint(event.payload?.from, positions, agents, layout);
      const to = messageEndpoint(event.payload?.to, positions, agents, layout);
      return from && to ? { id: event.seq, from, to, kind: event.payload?.kind || "note" } : null;
    })
    .filter(Boolean);
}

const LOOK_BACK = 20;

// The lamps of the office annunciator. Loop and lease alarms look at the
// newest log entries only.
export function officeAlarms(state, log = []) {
  const pending = (state?.approvals || []).filter((item) => item.state === "pending");
  const actions = pending.filter((item) => item.kind !== "role");
  const roles = pending.filter((item) => item.kind === "role");
  const questions = (state?.goals || []).filter((goal) => goal.state === "needs_input");
  const recent = log.slice(-LOOK_BACK);
  const loops = recent.filter((event) => event.kind === "loop");
  const leases = recent.filter((event) => event.kind === "lease_expired");
  return [
    { key: "permit", label: "Signature needed", detail: actions.map((item) => item.id).join(", "), tone: actions.length ? "red" : "off" },
    { key: "question", label: "Question to user", detail: questions.map((goal) => goal.id).join(", "), tone: questions.length ? "amber" : "off" },
    { key: "role", label: "New role", detail: roles.length ? `${roles.length} to approve` : "", tone: roles.length ? "amber" : "off" },
    { key: "loop", label: "Message loop", detail: loops.length ? (loops[loops.length - 1].payload?.agents || []).join(" ↔ ") : "", tone: loops.length ? "red" : "off" },
    { key: "lease", label: "Lease expired", detail: leases.length ? leases[leases.length - 1].payload?.task_id || "" : "", tone: leases.length ? "amber" : "off" },
  ];
}

// The key board: a key on its hook means the agent is in the Rest room. A
// key off the hook has a tag with the room where the agent is.
export function officeKeys(layout, agents = [], positions = {}) {
  return agents.map((agent) => {
    const roomId = positions[agent.id]?.room;
    const home = roomId === REST_ROOM_ID;
    return { id: agent.id, role: agent.role, state: agent.state, home, where: layout.roomsById[roomId]?.name || "Rest room", tokens: agent.tokens ?? 0 };
  });
}

function clip(text, size = 160) {
  const value = String(text ?? "");
  return value.length > size ? `${value.slice(0, size - 1)}…` : value;
}

// A short line for the shared log. `tone` selects the color of the entry.
export function describeEvent(event) {
  const payload = event.payload || {};
  switch (event.kind) {
    case "message":
      return {
        who: `${payload.from} → ${payload.to}`,
        text: `${payload.kind}: ${clip(payload.text)}`,
        tone: payload.kind === "question" ? "attention" : "info",
      };
    case "action":
      return {
        who: payload.agent_id || payload.tool || "action",
        text: `${payload.tool || "tool"} ${payload.state || ""}${payload.reason ? ` — ${clip(payload.reason, 100)}` : ""}${payload.policy ? ` (${payload.policy})` : ""}`,
        tone: payload.state === "refused" || payload.state === "failed" ? "danger" : payload.state === "checking" ? "attention" : "info",
      };
    case "approval":
      return {
        who: "approval",
        text: `${payload.state || "pending"}: ${clip(payload.summary || payload.kind || "")}`,
        tone: payload.state === "pending" ? "attention" : "info",
      };
    case "loop":
      return {
        who: "loop detection",
        text: `${(payload.agents || []).join(" ↔ ")} sent ${payload.messages ?? "many"} messages without a task change; their tasks are blocked`,
        tone: "danger",
      };
    case "lease_expired":
      return { who: payload.agent_id || "lease", text: `lease expired on ${payload.task_id || "a task"}`, tone: "attention" };
    case "goal":
      return {
        who: payload.id || "goal",
        text: `${payload.state || "changed"}${payload.question ? ` — ${clip(payload.question, 120)}` : ""}${payload.result ? ` — ${clip(payload.result, 120)}` : ""}`,
        tone: payload.state === "failed" ? "danger" : payload.state === "needs_input" ? "attention" : "info",
      };
    default:
      return null;
  }
}

const LOG_KINDS = new Set(["message", "action", "approval", "loop", "lease_expired", "goal"]);

// Adds the log events of `events` to `log` and keeps the newest `limit` entries.
export function mergeLog(log, events, limit = OFFICE_LOG_LIMIT) {
  const known = new Set(log.map((entry) => entry.seq));
  const added = events.filter((event) => LOG_KINDS.has(event.kind) && !known.has(event.seq));
  return [...log, ...added].sort((a, b) => a.seq - b.seq).slice(-limit);
}

// Events that change the office state, so the view reads the state again.
export function eventsChangeState(events) {
  return events.some((event) => event.kind !== "message");
}

export function officeSummary(state) {
  const goals = state?.goals || [];
  return {
    agents: (state?.agents || []).length,
    activeWorkers: state?.active_workers ?? 0,
    runningGoals: goals.filter((goal) => !["done", "failed", "cancelled"].includes(goal.state)).length,
    waitingApprovals: (state?.approvals || []).filter((item) => item.state === "pending").length,
  };
}
