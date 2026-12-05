// View model of the plane agent office: the building with floors and rooms,
// the place of each agent, message flights between agents, and the shared log.

export const OFFICE_VIEW_WIDTH = 1000;
const LABEL_WIDTH = 132;
const FLOOR_HEIGHT = 118;
const ROOM_GAP = 10;
const AGENT_ROOMS_PER_FLOOR = 5;
const SLOT = 30;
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

// The floors from the top: management, modules, plane rooms, and agent rooms.
export function buildOfficeLayout(rooms = []) {
  const byKind = (kinds) => rooms.filter((room) => kinds.includes(room.kind));
  const floors = [
    { name: "Management", rooms: byKind(["office"]) },
    { name: "Modules", rooms: byKind(["module"]) },
    { name: "Plane rooms", rooms: byKind(["plane"]) },
    ...chunk(byKind(["agent"]), AGENT_ROOMS_PER_FLOOR).map((items, index, all) => ({
      name: all.length > 1 ? `Agents ${index + 1}` : "Agents",
      rooms: items,
    })),
  ].filter((floor) => floor.rooms.length > 0);

  const placed = floors.map((floor, floorIndex) => {
    const y = floorIndex * FLOOR_HEIGHT;
    const count = Math.max(floor.rooms.length, floor.name.startsWith("Agents") ? AGENT_ROOMS_PER_FLOOR : 1);
    const width = (OFFICE_VIEW_WIDTH - LABEL_WIDTH - ROOM_GAP * (count + 1)) / count;
    return {
      name: floor.name,
      y,
      height: FLOOR_HEIGHT,
      rooms: floor.rooms.map((room, roomIndex) => ({
        id: room.id,
        name: room.name,
        kind: room.kind,
        x: LABEL_WIDTH + ROOM_GAP + roomIndex * (width + ROOM_GAP),
        y: y + ROOM_GAP,
        width,
        height: FLOOR_HEIGHT - ROOM_GAP * 2,
      })),
    };
  });
  const roomsById = Object.fromEntries(placed.flatMap((floor) => floor.rooms).map((room) => [room.id, room]));
  return { floors: placed, roomsById, width: OFFICE_VIEW_WIDTH, height: Math.max(placed.length, 1) * FLOOR_HEIGHT };
}

// The center point of the k-th person in a room. People fill rows under the room name.
function slotPosition(room, index) {
  const columns = Math.max(1, Math.floor((room.width - 16) / SLOT));
  const rows = Math.max(1, Math.floor((room.height - 40) / SLOT));
  const column = index % columns;
  const row = Math.min(Math.floor(index / columns), rows - 1);
  return { x: room.x + 8 + SLOT / 2 + column * SLOT, y: room.y + 34 + SLOT / 2 + row * SLOT };
}

// Positions of the orchestrator and of each agent. A person in an unknown room
// waits on the task board.
export function placePeople(layout, agents = [], orchestrator = {}) {
  const fallback = layout.roomsById["task-board"] || Object.values(layout.roomsById)[0];
  const counts = {};
  const positions = {};
  const people = [{ id: "orchestrator", room: orchestrator.room || "orchestrator" }, ...agents];
  for (const person of people) {
    const room = layout.roomsById[person.room] || fallback;
    if (!room) continue;
    const index = counts[room.id] || 0;
    counts[room.id] = index + 1;
    positions[person.id] = { ...slotPosition(room, index), room: room.id };
  }
  return positions;
}

// The point that a message goes from or to. A role name means the first agent
// with that role; the user is in the orchestrator office (one identity).
export function messageEndpoint(name, positions, agents = [], layout) {
  if (positions[name]) return positions[name];
  if (name === "user") return positions.orchestrator;
  const agent = agents.find((item) => item.role === name);
  if (agent && positions[agent.id]) return positions[agent.id];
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
