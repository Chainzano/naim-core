// View model of the plane agent office: a building section with floors, a
// stair shaft on the left, one shared Rest room for all free agents, and work
// offices with desks. It gives the place of each person, the walking route
// between two places, the office alarms, and the shared log.

export const OFFICE_VIEW_WIDTH = 820;
export const REST_ROOM_ID = "rest";
// The office service puts an agent in this room while the agent calls the
// model. The view shows it as the work offices: the agent sits at a desk.
export const WORK_ROOM_ID = "infer";
export const ORCHESTRATOR_ROOM_ID = "orchestrator";
export const BUILDING_LEFT = 40;
export const SHAFT_RIGHT = 130;
export const BUILDING_RIGHT = 780;
export const ROOF_HEIGHT = 56;
export const FLOOR_HEIGHT = 120;
export const KNOWLEDGE_ROOM_ID = "knowledge";
// The plane room of the bottom floor when the plane has no rooms of its own.
export const HANDS_ROOM_ID = "room:Hands";
// The rooms of the Knowledge floor, from the left: the archive is two rooms wide.
const KNOWLEDGE_FLOOR = [
  [KNOWLEDGE_ROOM_ID, "Knowledge Vault"],
  ["skills", "Skills"],
  ["interaction", "Interaction"],
];
const ROOMS_PER_FLOOR = 4;
const DESKS_PER_OFFICE = 2;
const STAIR_X = [120, 50];
// The standing people of a room are at least this far apart: the name label
// with the lamp over a head is about 44 units wide.
const STAND_STEP = 46;
// The seat of a desk is this far from the left side of its part of the room.
const SEAT_OFFSET = 22;
export const OFFICE_LOG_LIMIT = 200;

export const TASK_BOARD_ROOM_ID = "task-board";
// The board in the Task board room has places for this many task cards.
export const TASK_BOARD_CARDS = 9;
// The office keeps the closed tasks of a running goal in its state. They get no card.
const CLOSED_TASK_STATES = new Set(["done", "failed", "blocked", "cancelled"]);

// The cards on the task board: one card for each open task of the office, in
// the order the tasks came. The board is full at TASK_BOARD_CARDS cards; a
// newer task gets no card.
export function taskBoardCards(tasks = []) {
  return tasks
    .map((task, index) => ({ task, index }))
    .filter(({ task }) => !CLOSED_TASK_STATES.has(task?.state))
    .sort((a, b) => (Number(a.task?.created_at) || 0) - (Number(b.task?.created_at) || 0) || a.index - b.index)
    .slice(0, TASK_BOARD_CARDS)
    .map(({ task, index }) => ({ id: String(task?.id ?? index), state: String(task?.state || "ready") }));
}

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

// The places of the Rest room, in the order that free agents take them: two
// seats on the sofa, the coffee machine, the water cooler, then standing
// places. `x` is from the left wall; a negative `x` is from the right wall.
// The Rest room has no more places: it counts the other free agents.
export const REST_SPOTS = [
  { x: -92, pose: "sit", activity: "sofa" },
  { x: -60, pose: "sit", activity: "sofa" },
  { x: 76, pose: "stand", activity: "coffee" },
  { x: 128, pose: "stand", activity: "cooler" },
  { x: 166, pose: "stand", activity: "idle" },
  { x: 200, pose: "stand", activity: "idle" },
];
// The standing people of the other rooms: from this far from the left wall to
// this far from the right wall.
const STAND_LEFT = 26;
const STAND_RIGHT = 18;

// The seats of a room: the desks of a work office, the desk of the
// orchestrator, and the places of the Rest room.
function roomSeats(room) {
  const seat = (index, x, pose, activity) => ({ id: `${room.id}:${index}`, room: room.id, x, pose, activity });
  if (room.kind === "work") {
    const part = room.width / DESKS_PER_OFFICE;
    return Array.from({ length: DESKS_PER_OFFICE }, (_, index) => seat(index, room.x + index * part + SEAT_OFFSET, "sit", "desk"));
  }
  if (room.id === ORCHESTRATOR_ROOM_ID) {
    return [seat(0, room.x + SEAT_OFFSET + 8, "sit", "desk")];
  }
  if (room.id === REST_ROOM_ID) {
    return REST_SPOTS.map((spot, index) =>
      seat(index, spot.x < 0 ? room.x + room.width + spot.x : room.x + spot.x, spot.pose, spot.activity),
    );
  }
  return [];
}

// The floors from the top:
// - Management: Task board, the Rest room, the Orchestrator office;
// - Knowledge: the Knowledge Vault archive, Skills, Interaction;
// - Modules: other offices and modules of the plane, only when the plane has them;
// - Work offices: the desks of the agents, two in each office (`desks` is the number of desks);
// - Hands: the plane rooms with the machines.
export function buildOfficeLayout(rooms = [], desks = 0) {
  const byId = new Map(rooms.map((room) => [room.id, room]));
  const fixed = (id, name, kind, weight = 1) => ({ id, name: byId.get(id)?.name || name, kind, weight });
  const management = [
    fixed(TASK_BOARD_ROOM_ID, "Task board", "office"),
    { id: REST_ROOM_ID, name: "Rest room", kind: "rest", weight: 2 },
    fixed(ORCHESTRATOR_ROOM_ID, "Orchestrator office", "office"),
  ];
  const knowledge = KNOWLEDGE_FLOOR.map(([id, name], index) => fixed(id, name, "module", index === 0 ? 2 : 1));
  const placedIds = new Set([...management, ...knowledge].map((room) => room.id));
  const others = rooms.filter(
    (room) => (room.kind === "office" || room.kind === "module") && room.id !== WORK_ROOM_ID && !placedIds.has(room.id),
  );
  const planeRooms = rooms.filter((room) => room.kind === "plane");
  const handsRooms = planeRooms.length ? planeRooms : [{ id: HANDS_ROOM_ID, name: "Hands", kind: "plane" }];
  const workCount = Math.ceil(Math.max(desks, DESKS_PER_OFFICE) / DESKS_PER_OFFICE);
  const workOffices = Array.from({ length: workCount }, (_, index) => ({ id: `work-${index + 1}`, name: `Work office ${index + 1}`, kind: "work" }));
  const floors = [
    { name: "Management", rooms: management },
    { name: "Knowledge", rooms: knowledge },
    ...chunk(others, ROOMS_PER_FLOOR).map((items) => ({ name: "Modules", rooms: items })),
    ...chunk(workOffices, ROOMS_PER_FLOOR).map((items) => ({ name: "Work offices", rooms: items })),
    ...chunk(handsRooms, ROOMS_PER_FLOOR).map((items) => ({ name: "Hands", rooms: items })),
  ];

  const roomsWidth = BUILDING_RIGHT - SHAFT_RIGHT;
  const placed = floors.map((floor, index) => {
    const y = ROOF_HEIGHT + index * FLOOR_HEIGHT;
    const totalWeight = floor.rooms.reduce((sum, room) => sum + (room.weight || 1), 0);
    let x = SHAFT_RIGHT;
    return {
      index,
      name: floor.name,
      y,
      height: FLOOR_HEIGHT,
      level: y + FLOOR_HEIGHT - 4,
      stairX: STAIR_X[index % 2],
      rooms: floor.rooms.map((room) => {
        const width = (roomsWidth * (room.weight || 1)) / totalWeight;
        const placedRoom = { id: room.id, name: room.name, kind: room.kind, floor: index, x, y, width, height: FLOOR_HEIGHT };
        placedRoom.seats = roomSeats(placedRoom);
        x += width;
        return placedRoom;
      }),
    };
  });
  const roomsById = Object.fromEntries(placed.flatMap((floor) => floor.rooms).map((room) => [room.id, room]));
  for (const room of rooms) {
    if (isAgentRoom(room.id)) roomsById[room.id] = roomsById[REST_ROOM_ID];
  }
  const desksOfAgents = workOffices.flatMap((office) => roomsById[office.id].seats);
  roomsById[WORK_ROOM_ID] = { ...roomsById["work-1"], name: "Work offices" };
  const last = placed[placed.length - 1];
  return { floors: placed, roomsById, desks: desksOfAgents, width: OFFICE_VIEW_WIDTH, height: last.y + FLOOR_HEIGHT + 8 };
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

function seatPosition(layout, seat) {
  const room = layout.roomsById[seat.room];
  return { x: seat.x, y: layout.floors[room.floor].level, floor: room.floor, room: room.id, pose: seat.pose, activity: seat.activity, seat: seat.id };
}

// The standing places of a room: the x of each place from the left wall. A
// room has places for the people that it can hold inside its walls.
function standingPlaces(room, count) {
  if (room.id === REST_ROOM_ID) return [];
  const free = room.width - STAND_LEFT - STAND_RIGHT;
  const shown = Math.min(count, Math.floor(free / STAND_STEP) + 1);
  return Array.from({ length: shown }, (_, index) => STAND_LEFT + index * STAND_STEP);
}

// Positions of the orchestrator and of each agent: the feet of the figure on
// the floor of its room. An agent that calls the model sits at its own desk in
// the work offices; the orchestrator works at its own desk in its office. Free
// agents take the places of the Rest room. A person in an unknown room waits
// in the Rest room. The people that a room cannot hold get `hidden`: they are
// not drawn, and the room counts them.
export function placePeople(layout, agents = [], orchestrator = {}) {
  const fallback = layout.roomsById[REST_ROOM_ID];
  const positions = {};
  const orchestratorDesk = layout.roomsById[ORCHESTRATOR_ROOM_ID]?.seats?.[0];
  const orchestratorRoom = orchestrator.room || ORCHESTRATOR_ROOM_ID;
  const byRoom = new Map();
  if (orchestratorDesk && (orchestratorRoom === ORCHESTRATOR_ROOM_ID || orchestratorRoom === WORK_ROOM_ID)) {
    positions.orchestrator = seatPosition(layout, orchestratorDesk);
  } else {
    byRoom.set((layout.roomsById[orchestratorRoom] || fallback).id, ["orchestrator"]);
  }
  agents.forEach((agent, index) => {
    if (agent.room === WORK_ROOM_ID && layout.desks.length) {
      positions[agent.id] = seatPosition(layout, layout.desks[index % layout.desks.length]);
      return;
    }
    const room = layout.roomsById[agent.room] || fallback;
    if (!byRoom.has(room.id)) byRoom.set(room.id, []);
    byRoom.get(room.id).push(agent.id);
  });
  for (const [roomId, ids] of byRoom) {
    const room = layout.roomsById[roomId];
    const floor = layout.floors[room.floor];
    const spots = room.id === REST_ROOM_ID ? room.seats : [];
    const standing = ids.slice(spots.length);
    ids.slice(0, spots.length).forEach((id, index) => {
      positions[id] = seatPosition(layout, spots[index]);
    });
    const rest = room.id === REST_ROOM_ID;
    const xs = standingPlaces(room, standing.length);
    standing.forEach((id, index) => {
      const hidden = index >= xs.length;
      const x = room.x + (xs[Math.min(index, xs.length - 1)] ?? STAND_LEFT);
      positions[id] = { x, y: floor.level, floor: room.floor, room: room.id, pose: "stand", activity: rest ? "idle" : "", ...(hidden ? { hidden } : {}) };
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
export const LOWEST_ROLE_PRIORITY = 100;

// The office of an agent: its home role. A universal agent takes the role of
// its task while it works, but it stays in the universal office, so the
// offices do not change with each task.
export function agentOffice(agent) {
  return agent?.home_role || agent?.role || "other";
}

// The priority of each role of the office. 0 is the most important role.
export function rolePriorities(roles = []) {
  return Object.fromEntries(roles.map((role) => [role.name, role.priority ?? LOWEST_ROLE_PRIORITY]));
}

export const ORCHESTRATOR_COLOR = "var(--plate)";
// A role that is not in the office settings, for example the old role of an agent.
export const OTHER_ROLE_COLOR = "#4f584d";
export const STOPPED_ROLE_COLOR = "#7d857b";
const ROLE_PALETTE = ["var(--blue)", "var(--line-training)", "var(--line-knowledge)", "var(--line-voice)", "var(--line-llm)"];

// The color of each role in the office settings. The roles take the palette
// colors in turn: role priority first, then the name. So the colors follow
// the roles of the plane (for example analysis and action of SampleApp).
export function roleColors(roles = []) {
  const names = [...roles]
    .sort((a, b) => (a.priority ?? LOWEST_ROLE_PRIORITY) - (b.priority ?? LOWEST_ROLE_PRIORITY) || a.name.localeCompare(b.name))
    .map((role) => role.name);
  return Object.fromEntries(names.map((name, index) => [name, ROLE_PALETTE[index % ROLE_PALETTE.length]]));
}

export function roleColor(colors, role, state) {
  if (state === "stopped" || state === "blocked" || state === "failed") {
    return STOPPED_ROLE_COLOR;
  }
  return colors[role] || OTHER_ROLE_COLOR;
}

// The name from the agent profile (`office.agents`), or an empty text while
// the office model has not made the profile.
export function agentName(agent) {
  return agent?.profile_state === "ready" && typeof agent?.profile?.name === "string" ? agent.profile.name : "";
}

export function officeKeys(layout, agents = [], positions = {}, priorities = {}) {
  return agents.map((agent) => {
    const roomId = positions[agent.id]?.room;
    const home = roomId === REST_ROOM_ID;
    return {
      id: agent.id,
      name: agentName(agent),
      role: agent.role,
      priority: priorities[agent.role] ?? LOWEST_ROLE_PRIORITY,
      state: agent.state,
      home,
      where: layout.roomsById[roomId]?.name || "Rest room",
      tokens: agent.tokens ?? 0,
    };
  });
}

// The turns that applications (for example SampleApp) asked the office for. The
// leased turns come first; the waiting turns follow in the order of the task
// board: role priority, then age.
export function applicationTurns(tasks = [], priorities = {}) {
  const order = (turn) => (turn.state === "leased" ? 0 : 1);
  return tasks
    .filter((task) => task.kind === "app" && (task.state === "ready" || task.state === "leased"))
    .map((task) => ({
      id: task.id,
      role: task.role,
      title: task.title || "",
      origin: task.origin || "app",
      state: task.state,
      owner: task.owner || "",
      priority: priorities[task.role] ?? LOWEST_ROLE_PRIORITY,
      created: task.created_at ?? 0,
    }))
    .sort((a, b) => order(a) - order(b) || a.priority - b.priority || a.created - b.created);
}

function clip(text, size = 160) {
  const value = String(text ?? "");
  return value.length > size ? `${value.slice(0, size - 1)}…` : value;
}

const CARD_TITLE_CHARS = 80;
const CARD_TEXT_CHARS = 200;
const CARD_TIME = new Intl.DateTimeFormat("en-GB", { hour: "2-digit", minute: "2-digit" });
const CARD_DAY = new Intl.DateTimeFormat("en-GB", { day: "2-digit", month: "short" });
const CARD_FULL = new Intl.DateTimeFormat("en-GB", {
  day: "2-digit",
  month: "short",
  year: "numeric",
  hour: "2-digit",
  minute: "2-digit",
  second: "2-digit",
});

// The time card of a goal. The office writes a title and a short summary of
// each new goal (`card_title`, `card_summary`). Until then, and for a goal of
// an older office, the card shows the first line of the goal text.
export function goalCard(goal) {
  const text = String(goal?.text ?? "").trim();
  const title = String(goal?.card_title ?? "").trim() || clip(text.split("\n", 1)[0] || goal?.id || "Goal", CARD_TITLE_CHARS);
  const written = String(goal?.card_summary ?? "").trim();
  const writing = !written && goal?.card_state === "pending";
  const summary = written || (writing || text === title ? "" : clip(text.replace(/\s+/g, " "), CARD_TEXT_CHARS));
  return { title, summary, writing };
}

// The punch time of a card: hours and minutes, the day, and the full time.
export function cardTime(ms) {
  const value = Number(ms);
  if (!Number.isFinite(value) || value <= 0) return { time: "--:--", day: "", full: "", iso: "" };
  const date = new Date(value);
  return { time: CARD_TIME.format(date), day: CARD_DAY.format(date), full: CARD_FULL.format(date), iso: date.toISOString() };
}

// The result of a goal with a result schema is JSON (for example the analysis
// of SampleApp). The popup shows it as fields; any other result is Markdown.
export function parseGoalResult(text) {
  const source = String(text ?? "").trim();
  const fenced = source.match(/^```(?:json)?[ \t]*\n([\s\S]*?)\n```$/i);
  const body = fenced ? fenced[1].trim() : source;
  if (!/^[[{]/.test(body)) return null;
  try {
    const value = JSON.parse(body);
    return value && typeof value === "object" ? value : null;
  } catch {
    return null;
  }
}

const RESULT_WORDS = { id: "ID", ids: "IDs", ttl: "TTL", url: "URL", api: "API", gpu: "GPU", cpu: "CPU", llm: "LLM", vram: "VRAM" };
const RESULT_UNITS = { ms: 1, millis: 1, seconds: 1000, secs: 1000, sec: 1000, minutes: 60000, hours: 3600000 };
const RESULT_SHARE = /(^|_)(confidence|probability|score|share|ratio)$/;
const RESULT_TEXT_CHARS = 120;
const RESULT_ORDER = { value: 0, text: 1, list: 2, ids: 2, group: 3, groups: 3 };

function resultWords(key) {
  return String(key)
    .replace(/([a-z0-9])([A-Z])/g, "$1_$2")
    .split(/[_\s-]+/)
    .filter(Boolean)
    .map((word) => word.toLowerCase());
}

function resultLabel(words) {
  const text = words.map((word) => RESULT_WORDS[word] || word).join(" ");
  return text.charAt(0).toUpperCase() + text.slice(1);
}

// A time span: "45 s", "1 h 30 min", "2 days".
export function formatSpan(ms) {
  const value = Math.round(Number(ms));
  if (!Number.isFinite(value) || value < 0) return String(ms);
  if (value < 1000) return `${value} ms`;
  const seconds = Math.round(value / 1000);
  if (seconds < 60) return `${seconds} s`;
  const minutes = Math.round(seconds / 60);
  if (minutes < 60) return `${minutes} min`;
  const hours = Math.floor(minutes / 60);
  if (hours < 24) return minutes % 60 ? `${hours} h ${minutes % 60} min` : `${hours} h`;
  const days = Math.floor(hours / 24);
  const dayText = `${days} ${days === 1 ? "day" : "days"}`;
  return hours % 24 ? `${dayText} ${hours % 24} h` : dayText;
}

function scalarText(value) {
  if (value === null || value === undefined || value === "") return "—";
  if (typeof value === "boolean") return value ? "yes" : "no";
  if (typeof value === "number") return value.toLocaleString("en-GB");
  return String(value);
}

function isRecord(value) {
  return Boolean(value) && typeof value === "object" && !Array.isArray(value);
}

// The fields of a JSON result for the popup, in this order: short values,
// long texts, lists, then nested groups. A time in a key with a unit
// (`_seconds`, `_ms`) is a span; a confidence or score from 0 to 1 is a percent.
export function resultFields(record) {
  if (!isRecord(record)) return [];
  const fields = Object.entries(record).map(([key, value], index) => {
    const words = resultWords(key);
    const unit = RESULT_UNITS[words.at(-1)];
    if (typeof value === "number" && unit && words.length > 1) {
      return { key, index, kind: "value", label: resultLabel(words.slice(0, -1)), text: formatSpan(value * unit) };
    }
    const label = resultLabel(words);
    if (typeof value === "number" && RESULT_SHARE.test(words.join("_")) && value >= 0 && value <= 1) {
      return { key, index, kind: "value", label, text: `${Math.round(value * 100)}%` };
    }
    if (Array.isArray(value)) {
      if (value.some(isRecord)) return { key, index, kind: "groups", label, items: value };
      return { key, index, kind: words.at(-1) === "ids" ? "ids" : "list", label, items: value.map(scalarText) };
    }
    if (isRecord(value)) return { key, index, kind: "group", label, value };
    const text = scalarText(value);
    const long = typeof value === "string" && (text.length > RESULT_TEXT_CHARS || text.includes("\n"));
    return { key, index, kind: long ? "text" : "value", label, text };
  });
  return fields.sort((a, b) => RESULT_ORDER[a.kind] - RESULT_ORDER[b.kind] || a.index - b.index);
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
        tone:
          payload.state === "failed"
            ? "danger"
            : payload.state === "needs_input" || payload.state === "waiting_approval"
              ? "attention"
              : "info",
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
