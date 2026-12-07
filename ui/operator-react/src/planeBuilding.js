// Layout of the building section of a plane (campus stage 3). The office of
// the plane is a building: management on the top, the knowledge floor, the
// offices of the roles, the hands, the reception with the mail room, and
// the engine room (the runtime) in the basement. A stair shaft on the left
// joins the floors.
//
// As in the office tab, the room of an agent gives its place: an agent that
// calls the model sits at its own desk, a free agent is in the rest room, and
// an agent can stand at the task board, at the tools or in the knowledge
// archive. When the room changes, the agent walks to the new place.
import {
  HANDS_ROOM_ID,
  KNOWLEDGE_ROOM_ID,
  LOWEST_ROLE_PRIORITY,
  TASK_BOARD_ROOM_ID,
  WORK_ROOM_ID,
  rolePriorities,
} from "./office.js";

export const DESKS_PER_OFFICE = 40;
export const DESKS_IN_ROW = 20;
// The section draws at most 16 offices; the other offices are bars on one
// collapsed floor.
const MAX_OFFICES = 16;
export const MAX_BARS = 60;
// The most people that each place draws; the others are in the count only.
export const MAX_SHOWN = { rest: 14, board: 12, knowledge: 10, reception: 8, hands: 7 };

export const VIEW_WIDTH = 1000;
export const SHAFT_LEFT = 44;
export const ROOMS_LEFT = 92;
export const ROOMS_RIGHT = 980;
export const ROOF_HEIGHT = 44;
const FLOOR_HEIGHTS = { management: 104, knowledge: 62, work: 88, collapsed: 62, hands: 60, reception: 88, engine: 84 };
const STAIR_X = [84, 52];
// The head of a walking person is this far above the floor.
const WALK_ABOVE_FLOOR = 17;

const WORKING_STATES = new Set(["working", "merging", "planning"]);
const FAILED_STATES = new Set(["failed", "blocked", "stopped"]);
const DOING_TASK_STATES = new Set(["leased", "running", "merging"]);
const CLOSED_TASK_STATES = new Set(["done", "failed", "blocked", "cancelled"]);

// working: lit lamp; waiting: open lamp; failed: red lamp; idle: no lamp.
export function agentTone(state) {
  if (WORKING_STATES.has(state)) return "working";
  if (FAILED_STATES.has(state)) return "failed";
  if (state === "waiting") return "waiting";
  return "idle";
}

function countTones(agents) {
  const counts = { working: 0, waiting: 0, failed: 0, idle: 0 };
  for (const agent of agents) counts[agentTone(agent.state)] += 1;
  return counts;
}

const byId = (left, right) => String(left.id).localeCompare(String(right.id));

// The offices: the agents of one role in groups of DESKS_PER_OFFICE, the
// roles in priority order, then by name. Each agent has its own desk.
export function buildingOffices(agents = [], roles = []) {
  const priorities = rolePriorities(roles);
  const byRole = new Map();
  for (const agent of agents) {
    const role = agent.role || "other";
    if (!byRole.has(role)) byRole.set(role, []);
    byRole.get(role).push(agent);
  }
  const rank = (role) => priorities[role] ?? LOWEST_ROLE_PRIORITY;
  const order = [...byRole.keys()].sort((left, right) => rank(left) - rank(right) || left.localeCompare(right));
  const offices = [];
  for (const role of order) {
    const members = [...byRole.get(role)].sort(byId);
    for (let start = 0, number = 1; start < members.length; start += DESKS_PER_OFFICE, number += 1) {
      const group = members.slice(start, start + DESKS_PER_OFFICE);
      offices.push({ key: `${role}-${number}`, role, number, agents: group, ...countTones(group) });
    }
  }
  return offices;
}

// Two offices on each work floor; the offices after `max` are hidden.
export function workFloors(offices = [], max = MAX_OFFICES) {
  const shown = offices.slice(0, max);
  const floors = [];
  for (let index = 0; index < shown.length; index += 2) floors.push(shown.slice(index, index + 2));
  return { floors, hidden: offices.slice(max) };
}

// The columns of the task board.
export function taskCounts(tasks = []) {
  const counts = { todo: 0, doing: 0, done: 0 };
  for (const task of tasks) {
    const state = task?.state;
    if (state === "done") counts.done += 1;
    else if (DOING_TASK_STATES.has(state)) counts.doing += 1;
    else if (!CLOSED_TASK_STATES.has(state)) counts.todo += 1;
  }
  return counts;
}

// The papers in the mail room: open permits and questions of the goals.
export function mailCount(office) {
  const permits = (office?.approvals || []).filter((item) => (item.state || "pending") === "pending").length;
  const questions = (office?.goals || []).filter((goal) => goal.state === "needs_input").length;
  return { permits, questions, total: permits + questions };
}

// The place of an agent from its room: desk (the model call), board, hands
// (the plane rooms with the tools), knowledge (the archive and the skills),
// reception (the chat), or rest (a free agent and an unknown room).
export function agentZone(agent, planeRooms = new Set()) {
  const room = agent?.room;
  if (room === WORK_ROOM_ID) return "desk";
  if (room === TASK_BOARD_ROOM_ID) return "board";
  if (room === HANDS_ROOM_ID || planeRooms.has(room)) return "hands";
  if (room === KNOWLEDGE_ROOM_ID || room === "skills") return "knowledge";
  if (room === "interaction") return "reception";
  return "rest";
}

// The floors from the top, their height and the places of the rooms.
export function buildingLayout({ office, llmPlane = false, officeEnabled = false }) {
  const offices = buildingOffices(office?.agents || [], office?.roles || []);
  const { floors: pairs, hidden } = workFloors(offices);
  const showOffice = officeEnabled && Boolean(office);
  const floors = [];
  // The management floor is the Office tab: it stays when the office is loading or does not answer.
  if (officeEnabled) floors.push({ key: "management" });
  if (llmPlane) floors.push({ key: "knowledge" });
  if (showOffice) pairs.forEach((pair, index) => floors.push({ key: `work-${index}`, kind: "work", pair }));
  if (showOffice && hidden.length) floors.push({ key: "collapsed" });
  if (showOffice) floors.push({ key: "hands" });
  if (llmPlane || showOffice) floors.push({ key: "reception" });
  floors.push({ key: "engine" });

  let y = ROOF_HEIGHT + 8;
  let number = floors.filter((floor) => floor.key !== "engine" && floor.key !== "collapsed").length;
  floors.forEach((floor, index) => {
    floor.index = index;
    floor.h = FLOOR_HEIGHTS[floor.kind || floor.key];
    floor.y = y;
    floor.walkY = y + floor.h - WALK_ABOVE_FLOOR;
    floor.stairX = STAIR_X[index % 2];
    floor.label = floor.key === "engine" ? "B" : floor.key === "collapsed" ? "…" : String(number--);
    y += floor.h;
  });

  const inner = ROOMS_RIGHT - ROOMS_LEFT;
  const boxes = new Map();
  for (const floor of floors) {
    if (floor.kind !== "work") continue;
    floor.pair.forEach((item, index) => boxes.set(item.key, { x: ROOMS_LEFT + (index * inner) / 2, width: inner / 2, floor }));
  }
  const bars = new Map(hidden.slice(0, MAX_BARS).map((item, index) => [item.key, ROOMS_LEFT + 260 + index * 11]));
  return {
    floors,
    byKey: Object.fromEntries(floors.map((floor) => [floor.key, floor])),
    offices,
    hidden,
    boxes,
    bars,
    showOffice,
    llmPlane,
    inner,
    // The task board and the rest room on the management floor.
    boardLeft: ROOMS_LEFT + inner * 0.34,
    restLeft: ROOMS_LEFT + inner * 0.62,
    receptionRight: showOffice && llmPlane ? ROOMS_LEFT + inner * 0.6 : showOffice ? ROOMS_LEFT : ROOMS_RIGHT,
    height: y + 18,
    // The same key means the same floors: people can walk between two reads.
    key: floors.map((floor) => (floor.pair ? floor.pair.map((item) => item.key).join("+") : floor.key)).join("|"),
  };
}

// The desk of an agent. The desk of an office on the collapsed floor is its bar.
function deskPlace(layout, office, index) {
  const box = layout.boxes.get(office.key);
  if (!box) {
    const floor = layout.byKey.collapsed;
    return { zone: "desk", x: (layout.bars.get(office.key) ?? ROOMS_LEFT + 250) + 4, y: floor.walkY, floor: floor.index, shown: false };
  }
  const step = (box.width - 20) / DESKS_IN_ROW;
  return {
    zone: "desk",
    x: box.x + 10 + (index % DESKS_IN_ROW) * step + step / 2,
    y: box.floor.y + 32 + Math.floor(index / DESKS_IN_ROW) * 26,
    floor: box.floor.index,
    shown: true,
  };
}

// The place number `index` of a zone. The people after MAX_SHOWN stand at
// the door and are not drawn.
function zonePlace(layout, zone, index) {
  const shown = index < MAX_SHOWN[zone];
  const at = (floor, x, y, doorX) => ({ zone, x: shown ? x : doorX, y, floor: floor.index, shown });
  const { byKey } = layout;
  if (zone === "board") {
    const step = Math.min(17, (layout.restLeft - layout.boardLeft - 40) / MAX_SHOWN.board);
    return at(byKey.management, layout.boardLeft + 28 + index * step, byKey.management.y + 78, layout.boardLeft + 14);
  }
  if (zone === "knowledge") {
    return at(byKey.knowledge, ROOMS_LEFT + 150 + index * 17, byKey.knowledge.walkY, ROOMS_LEFT + 136);
  }
  if (zone === "reception") {
    return at(byKey.reception, ROOMS_LEFT + 190 + index * 17, byKey.reception.walkY, ROOMS_LEFT + 176);
  }
  if (zone === "hands") {
    return at(byKey.hands, ROOMS_LEFT + 279 + index * 88, byKey.hands.walkY, ROOMS_LEFT + 180);
  }
  return at(byKey.management, layout.restLeft + 100 + index * 16, byKey.management.y + 62, layout.restLeft + 50);
}

// The place of each agent: its desk, or a place in its zone in the order of the ids.
export function agentPlaces(layout, agents = [], planeRooms = new Set()) {
  const places = {};
  if (!layout.showOffice) return places;
  const desks = new Map();
  for (const office of layout.offices) office.agents.forEach((agent, index) => desks.set(agent.id, [office, index]));
  const zones = { rest: [], board: [], knowledge: [], reception: [], hands: [] };
  for (const agent of [...agents].sort(byId)) {
    let zone = agentZone(agent, planeRooms);
    if (zone === "knowledge" && !layout.byKey.knowledge) zone = "rest";
    if (zone === "reception" && !layout.llmPlane) zone = "rest";
    if (zone === "desk") places[agent.id] = deskPlace(layout, ...desks.get(agent.id));
    else zones[zone].push(agent.id);
  }
  for (const [zone, ids] of Object.entries(zones)) {
    ids.forEach((id, index) => {
      places[id] = zonePlace(layout, zone, index);
    });
  }
  return places;
}

// The walking route: off the place to the floor, along the floor to the stair
// shaft, down or up the flights, along the new floor, and to the new place.
export function buildingRoute(layout, from, to) {
  const { floors } = layout;
  const start = floors[from.floor];
  const end = floors[to.floor];
  const points = [[from.x, from.y], [from.x, start.walkY]];
  if (from.floor !== to.floor) {
    points.push([ROOMS_LEFT, start.walkY]);
    const step = to.floor > from.floor ? 1 : -1;
    for (let index = from.floor; ; index += step) {
      points.push([floors[index].stairX, floors[index].walkY]);
      if (index === to.floor) break;
    }
    points.push([ROOMS_LEFT, end.walkY]);
  }
  points.push([to.x, end.walkY], [to.x, to.y]);
  return points.filter((point, index) => index === 0 || point[0] !== points[index - 1][0] || point[1] !== points[index - 1][1]);
}

// The zigzag steps of the stair flights between the floors, at the feet of the people.
export function stairFlights(layout, feet = WALK_ABOVE_FLOOR - 4) {
  const floors = layout.floors.filter((floor) => floor.key !== "engine");
  return floors.slice(1).map((floor, index) => {
    const upper = floors[index];
    const steps = 6;
    const dx = (floor.stairX - upper.stairX) / steps;
    const dy = (floor.walkY - upper.walkY) / steps;
    let x = upper.stairX;
    let y = upper.walkY + feet;
    let d = `M ${x} ${y.toFixed(1)}`;
    for (let step = 0; step < steps; step += 1) {
      y += dy;
      d += ` V ${y.toFixed(1)}`;
      x += dx;
      d += ` H ${x.toFixed(1)}`;
    }
    return { key: floor.key, d };
  });
}
