// Layout of the building section of a plane (campus stage 3). The office of
// the plane is a building: management on the top, the knowledge floor, the
// offices of the roles, the hands, the reception with the mail room, and
// the engine room (the runtime) in the basement. A stair shaft on the left
// joins the floors.
//
// The section draws the people and the furniture of the Office tab at the
// scale ART_SCALE (components/OfficeArt.jsx). As in the office tab, the room
// of an agent gives its place: an agent that calls the model sits at a desk,
// a free agent is in the rest room, and an agent can stand at the task
// board, at the machine of a tool or at a bookshelf. When the room changes,
// the agent walks to the new place. A place draws a limited number of
// people (MAX_SHOWN, DRAWN_DESKS); the others are in the counts only.
import {
  HANDS_ROOM_ID,
  KNOWLEDGE_ROOM_ID,
  LOWEST_ROLE_PRIORITY,
  REST_SPOTS,
  TASK_BOARD_ROOM_ID,
  WORK_ROOM_ID,
  agentOffice,
  rolePriorities,
} from "./office.js";

export const ART_SCALE = 0.7;
export const DESKS_PER_OFFICE = 40;
// Each office draws two rows of desks. The agents at the drawn desks are the
// agents at desks in the order failed, waiting, working, idle.
export const DESKS_IN_ROW = 6;
export const DRAWN_DESKS = 12;
// The section draws at most 16 offices; the other offices are bars on one
// collapsed floor.
const MAX_OFFICES = 16;
export const MAX_BARS = 60;
// Bookshelves of the knowledge floor and machines of the Hands floor.
export const SHELVES = 8;
export const SHELF_STEP = 54;
export const MAX_MACHINES = 8;
export const MACHINE_STEP = 86;
// Free agents more than the places of the Rest room stand between the places.
const REST_CROWD = [250, 290];
// The most people that each place draws; the others are in the count only.
export const MAX_SHOWN = { rest: REST_SPOTS.length + REST_CROWD.length, board: 6, knowledge: SHELVES, reception: 7, hands: MAX_MACHINES };

export const VIEW_WIDTH = 1000;
export const SHAFT_LEFT = 44;
export const ROOMS_LEFT = 92;
export const ROOMS_RIGHT = 980;
export const ROOF_HEIGHT = 44;
const FLOOR_HEIGHTS = { management: 120, knowledge: 100, work: 128, collapsed: 62, hands: 112, reception: 100, engine: 112 };
// The feet of the people are this far above the slab of the floor below.
const FEET_ABOVE_SLAB = 5;
// The feet of the first row of desks are this far below the top of a work floor.
const FIRST_ROW_FEET = 76;
const STAIR_X = [84, 52];
// The left of the bookshelves and the machines.
export const SHELVES_LEFT = ROOMS_LEFT + 200;
export const MACHINES_LEFT = ROOMS_LEFT + 180;

const WORKING_STATES = new Set(["working", "merging", "planning"]);
const FAILED_STATES = new Set(["failed", "blocked", "stopped"]);
const DOING_TASK_STATES = new Set(["leased", "running", "merging"]);
const CLOSED_TASK_STATES = new Set(["done", "failed", "blocked", "cancelled"]);
const TONE_RANK = { failed: 0, waiting: 1, working: 2, idle: 3 };
// The machines of the tools from the left: reading, knowledge, internal, outside, dangerous.
const EFFECT_ORDER = ["read", "knowledge_write", "internal", "external", "dangerous"];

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

// The offices: the agents of one home role in groups of DESKS_PER_OFFICE, the
// roles in priority order, then by name.
export function buildingOffices(agents = [], roles = []) {
  const priorities = rolePriorities(roles);
  const byRole = new Map();
  for (const agent of agents) {
    const role = agentOffice(agent);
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

// The columns of the task board. The office state lists only the tasks of
// open goals; its `task_counts` (todo, doing, done in the last 24 hours) also
// count the tasks of closed goals. Without them the board counts the list.
export function taskCounts(tasks = [], officeCounts = null) {
  if (officeCounts && typeof officeCounts === "object") {
    return { todo: Number(officeCounts.todo) || 0, doing: Number(officeCounts.doing) || 0, done: Number(officeCounts.done) || 0 };
  }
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

// The tools of the office as machines, in the order of their effect, then
// by name. The first MAX_MACHINES get a place on the Hands floor.
export function officeMachines(office) {
  const tools = office?.settings?.tools || {};
  const rank = (effect) => {
    const index = EFFECT_ORDER.indexOf(effect);
    return index < 0 ? EFFECT_ORDER.length : index;
  };
  return Object.entries(tools)
    .map(([name, tool]) => ({ name, effect: String(tool?.effect || "") }))
    .sort((left, right) => rank(left.effect) - rank(right.effect) || left.name.localeCompare(right.name));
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
    floor.level = y + floor.h - FEET_ABOVE_SLAB;
    floor.walkY = floor.level;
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
  const allMachines = showOffice ? officeMachines(office) : [];
  const machines = allMachines.slice(0, MAX_MACHINES).map((machine, index) => ({ ...machine, x: MACHINES_LEFT + index * MACHINE_STEP }));
  return {
    floors,
    byKey: Object.fromEntries(floors.map((floor) => [floor.key, floor])),
    offices,
    hidden,
    boxes,
    bars,
    machines,
    hiddenMachines: allMachines.length - machines.length,
    showOffice,
    llmPlane,
    inner,
    // The task board and the rest room on the management floor.
    boardLeft: ROOMS_LEFT + inner * 0.3,
    restLeft: ROOMS_LEFT + inner * 0.6,
    receptionRight: showOffice && llmPlane ? ROOMS_LEFT + inner * 0.6 : showOffice ? ROOMS_LEFT : ROOMS_RIGHT,
    height: y + 18,
    // The same key means the same floors: people can walk between two reads.
    key: floors.map((floor) => (floor.pair ? floor.pair.map((item) => item.key).join("+") : floor.key)).join("|"),
  };
}

// The seat of the drawn desk `slot` of an office: the feet of the person.
export function deskSeat(box, slot) {
  const step = (box.width - 40) / DESKS_IN_ROW;
  return {
    x: box.x + 22 + (slot % DESKS_IN_ROW) * step,
    y: slot < DESKS_IN_ROW ? box.floor.y + FIRST_ROW_FEET : box.floor.level,
  };
}

// The local width of the rest room in the units of the furniture.
export function restRoomWidth(layout) {
  return (ROOMS_RIGHT - layout.restLeft) / ART_SCALE;
}

// The desk of an agent: a drawn desk, the door of its office (more agents
// at desks than drawn desks), or the bar of its office on the collapsed floor.
function deskPlace(layout, office, slot) {
  const box = layout.boxes.get(office.key);
  if (!box) {
    const floor = layout.byKey.collapsed;
    return { zone: "desk", x: (layout.bars.get(office.key) ?? ROOMS_LEFT + 250) + 4, y: floor.level, floor: floor.index, shown: false };
  }
  if (slot >= DRAWN_DESKS) {
    return { zone: "desk", x: box.x + box.width - 16, y: box.floor.level, floor: box.floor.index, shown: false };
  }
  return { zone: "desk", ...deskSeat(box, slot), slot, floor: box.floor.index, shown: true, pose: "sit", activity: "desk" };
}

// The place number `index` of a zone. The people after MAX_SHOWN stand at
// the door and are not drawn.
function zonePlace(layout, zone, index) {
  const shown = index < MAX_SHOWN[zone];
  const { byKey } = layout;
  const at = (floor, x, doorX, extra = {}) => ({ zone, x: shown ? x : doorX, y: floor.level, floor: floor.index, shown, pose: "stand", ...(shown ? extra : {}) });
  if (zone === "board") {
    return at(byKey.management, layout.boardLeft + 34 + index * 30, layout.boardLeft + 14);
  }
  if (zone === "knowledge") {
    return at(byKey.knowledge, SHELVES_LEFT + (index * SHELF_STEP + 25) * ART_SCALE, SHELVES_LEFT - 14, { activity: "idle" });
  }
  if (zone === "reception") {
    return at(byKey.reception, ROOMS_LEFT + 200 + index * 30, ROOMS_LEFT + 186);
  }
  if (zone === "hands") {
    const machine = layout.machines[index];
    const x = machine ? machine.x + MACHINE_STEP - 22 : MACHINES_LEFT + index * MACHINE_STEP + 40;
    return at(byKey.hands, x, ROOMS_LEFT + 170);
  }
  // The rest room: the places of the Office tab, then the crowd between them.
  const width = restRoomWidth(layout);
  const spot = REST_SPOTS[index];
  const local = spot ? (spot.x < 0 ? width + spot.x : spot.x) : REST_CROWD[index - REST_SPOTS.length] ?? 0;
  return at(byKey.management, layout.restLeft + local * ART_SCALE, layout.restLeft + 10, {
    pose: spot?.pose || "stand",
    activity: spot?.activity || "idle",
  });
}

// The place of each agent: a drawn desk, or a place in its zone in the order of the ids.
export function agentPlaces(layout, agents = [], planeRooms = new Set()) {
  const places = {};
  if (!layout.showOffice) return places;
  const officeOf = new Map();
  for (const office of layout.offices) for (const agent of office.agents) officeOf.set(agent.id, office);
  const atDesks = new Map();
  const zones = { rest: [], board: [], knowledge: [], reception: [], hands: [] };
  for (const agent of [...agents].sort(byId)) {
    let zone = agentZone(agent, planeRooms);
    if (zone === "knowledge" && !layout.byKey.knowledge) zone = "rest";
    if (zone === "reception" && !layout.llmPlane) zone = "rest";
    if (zone === "desk") {
      const office = officeOf.get(agent.id);
      if (!atDesks.has(office)) atDesks.set(office, []);
      atDesks.get(office).push(agent);
    } else {
      zones[zone].push(agent.id);
    }
  }
  for (const [office, list] of atDesks) {
    // The agents with a problem get the drawn desks first. The drawn agents sit
    // in the order of the ids, so a change of state does not move an agent to
    // another desk.
    list.sort((left, right) => TONE_RANK[agentTone(left.state)] - TONE_RANK[agentTone(right.state)] || byId(left, right));
    const drawn = list.slice(0, DRAWN_DESKS).sort(byId);
    [...drawn, ...list.slice(DRAWN_DESKS)].forEach((agent, slot) => {
      places[agent.id] = deskPlace(layout, office, slot);
    });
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
export function stairFlights(layout) {
  const floors = layout.floors.filter((floor) => floor.key !== "engine");
  return floors.slice(1).map((floor, index) => {
    const upper = floors[index];
    const steps = 6;
    const dx = (floor.stairX - upper.stairX) / steps;
    const dy = (floor.walkY - upper.walkY) / steps;
    let x = upper.stairX;
    let y = upper.walkY;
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
