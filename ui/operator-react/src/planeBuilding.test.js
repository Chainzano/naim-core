import { describe, expect, it } from "vitest";
import {
  ART_SCALE,
  DESKS_IN_ROW,
  DRAWN_DESKS,
  MAX_MACHINES,
  MAX_SHOWN,
  ROOMS_LEFT,
  ROOMS_RIGHT,
  agentPlaces,
  agentTone,
  agentZone,
  buildingLayout,
  buildingOffices,
  buildingRoute,
  deskSeat,
  mailCount,
  officeMachines,
  taskCounts,
  workFloors,
} from "./planeBuilding.js";
import { agentOffice } from "./office.js";

const agent = (id, role, state = "working") => ({ id, role, state });

describe("plane building", () => {
  it("maps the agent states to tones", () => {
    expect(["working", "merging", "planning"].map(agentTone)).toEqual(["working", "working", "working"]);
    expect(agentTone("waiting")).toBe("waiting");
    expect(["failed", "blocked", "stopped"].map(agentTone)).toEqual(["failed", "failed", "failed"]);
    expect(agentTone("idle")).toBe("idle");
    expect(agentTone(undefined)).toBe("idle");
  });

  it("puts the agents of a role into offices of 40 desks in role priority order", () => {
    const agents = [
      ...Array.from({ length: 45 }, (_, index) => agent(`a-${String(index).padStart(2, "0")}`, "analysis", index % 3 ? "working" : "idle")),
      agent("b-1", "action", "waiting"),
      agent("c-1", "zeta", "failed"),
      agent("d-1", undefined),
    ];
    const roles = [{ name: "action", priority: 10 }, { name: "analysis", priority: 0 }];
    const offices = buildingOffices(agents, roles);
    expect(offices.map((office) => office.key)).toEqual(["analysis-1", "analysis-2", "action-1", "other-1", "zeta-1"]);
    expect(offices[0].agents).toHaveLength(40);
    expect(offices[1].agents).toHaveLength(5);
    expect(offices[0].idle + offices[0].working).toBe(40);
    expect(offices[2]).toMatchObject({ waiting: 1, working: 0 });
    expect(offices[4]).toMatchObject({ failed: 1 });
  });

  it("keeps a universal agent in the universal office while it works on a task of a role", () => {
    const universal = (id, role, state) => ({ ...agent(id, role, state), home_role: "universal" });
    const roles = [{ name: "analysis", priority: 0 }, { name: "action", priority: 10 }];
    const before = [universal("agent-7", "universal", "idle"), universal("agent-8", "universal", "idle"), agent("agent-1", "analysis")];
    const after = [universal("agent-7", "action", "working"), universal("agent-8", "analysis", "working"), agent("agent-1", "analysis")];
    for (const agents of [before, after]) {
      const offices = buildingOffices(agents, roles);
      expect(offices.map((office) => office.key)).toEqual(["analysis-1", "universal-1"]);
      expect(offices[1].agents.map((item) => item.id)).toEqual(["agent-7", "agent-8"]);
    }
    expect(buildingOffices(after, roles)[1]).toMatchObject({ working: 2, idle: 0 });
    // An agent without a home role (an older office) stays in the office of its role.
    expect([agentOffice({ role: "audit" }), agentOffice({ home_role: "", role: "audit" }), agentOffice({})]).toEqual(["audit", "audit", "other"]);
  });

  it("puts two offices on a floor and hides the offices after the limit", () => {
    const offices = Array.from({ length: 19 }, (_, index) => ({ key: `o-${index}` }));
    const { floors, hidden } = workFloors(offices, 16);
    expect(floors).toHaveLength(8);
    expect(floors.every((floor) => floor.length === 2)).toBe(true);
    expect(hidden.map((office) => office.key)).toEqual(["o-16", "o-17", "o-18"]);
    expect(workFloors(offices.slice(0, 3)).floors.map((floor) => floor.length)).toEqual([2, 1]);
  });

  it("counts the task board columns and the mail", () => {
    const tasks = ["ready", "queued", "leased", "running", "done", "failed", "cancelled"].map((state) => ({ state }));
    expect(taskCounts(tasks)).toEqual({ todo: 2, doing: 2, done: 1 });
    // The counts of the office also count the tasks of closed goals.
    expect(taskCounts([], { todo: 3, doing: "1", done: 310 })).toEqual({ todo: 3, doing: 1, done: 310 });
    const office = {
      approvals: [{ state: "pending" }, { state: "approved" }, {}],
      goals: [{ state: "needs_input" }, { state: "running" }],
    };
    expect(mailCount(office)).toEqual({ permits: 2, questions: 1, total: 3 });
    expect(mailCount(null)).toEqual({ permits: 0, questions: 0, total: 0 });
  });

  it("gives the place of an agent from its room", () => {
    const zone = (room) => agentZone({ id: "a", room }, new Set(["room:Lab"]));
    expect(["infer", "task-board", "room:Hands", "room:Lab", "knowledge", "skills", "interaction", "rest", "agent:a", undefined].map(zone)).toEqual([
      "desk", "board", "hands", "hands", "knowledge", "knowledge", "reception", "rest", "rest", "rest",
    ]);
  });

  it("puts each agent at its desk or in a place of its zone", () => {
    const agents = [
      ...Array.from({ length: 700 }, (_, index) => ({ id: `a-${String(index).padStart(3, "0")}`, role: "analysis", state: "working", room: "infer" })),
      ...Array.from({ length: 20 }, (_, index) => ({ id: `r-${String(index).padStart(2, "0")}`, role: "review", state: "idle", room: "rest" })),
      { id: "b-1", role: "review", state: "working", room: "task-board" },
      { id: "k-1", role: "review", state: "working", room: "knowledge" },
    ];
    const office = { agents, roles: [{ name: "analysis", priority: 0 }, { name: "review", priority: 10 }] };
    const layout = buildingLayout({ office, llmPlane: true, officeEnabled: true });
    expect(layout.floors.map((floor) => floor.key)).toEqual([
      "management", "knowledge", "work-0", "work-1", "work-2", "work-3", "work-4", "work-5", "work-6", "work-7",
      "collapsed", "hands", "reception", "engine",
    ]);
    const places = agentPlaces(layout, agents);
    expect(places["a-000"]).toMatchObject({ zone: "desk", shown: true, floor: 2 });
    // The 17th analysis office is on the collapsed floor: its desks are not drawn.
    expect(places["a-640"]).toMatchObject({ zone: "desk", shown: false, floor: 10 });
    expect(places["r-00"]).toMatchObject({ zone: "rest", shown: true, floor: 0 });
    expect(places[`r-${String(MAX_SHOWN.rest).padStart(2, "0")}`]).toMatchObject({ zone: "rest", shown: false });
    expect(places["b-1"]).toMatchObject({ zone: "board", shown: true, floor: 0 });
    expect(places["k-1"]).toMatchObject({ zone: "knowledge", shown: true, floor: 1 });
    // Without the knowledge floor, the reader waits in the rest room.
    const noKnowledge = buildingLayout({ office, llmPlane: false, officeEnabled: true });
    expect(agentPlaces(noKnowledge, agents)["k-1"].zone).toBe("rest");
  });

  it("orders the machines of the tools by effect and draws them inside the Hands floor", () => {
    const tools = Object.fromEntries([
      ["zeta_delete", "dangerous"], ["alpha_read", "read"], ["mail", "external"], ["note", "knowledge_write"],
      ["sort", "internal"], ["beta_read", "read"], ["odd", ""], ["gamma_read", "read"], ["x_internal", "internal"],
    ].map(([name, effect]) => [name, { effect }]));
    const office = { agents: [], roles: [], settings: { tools } };
    expect(officeMachines(office).map((machine) => machine.name)).toEqual([
      "alpha_read", "beta_read", "gamma_read", "note", "sort", "x_internal", "mail", "zeta_delete", "odd",
    ]);
    expect(officeMachines(null)).toEqual([]);
    const layout = buildingLayout({ office, llmPlane: true, officeEnabled: true });
    expect(layout.machines).toHaveLength(MAX_MACHINES);
    expect(layout.hiddenMachines).toBe(1);
    // The widest machine (the robot arm) is 60 art units wide.
    for (const machine of layout.machines) expect(machine.x + 60 * ART_SCALE).toBeLessThan(ROOMS_RIGHT);
  });

  it("puts the drawn desks in two rows inside the office", () => {
    const agents = Array.from({ length: 40 }, (_, index) => agent(`a-${index}`, "analysis"));
    const layout = buildingLayout({ office: { agents, roles: [] }, llmPlane: true, officeEnabled: true });
    const box = [...layout.boxes.values()][0];
    const seats = Array.from({ length: DRAWN_DESKS }, (_, slot) => deskSeat(box, slot));
    expect(new Set(seats.map((seat) => seat.y)).size).toBe(2);
    expect(seats[0].y).toBeLessThan(seats[DESKS_IN_ROW].y);
    expect(seats[DESKS_IN_ROW].y).toBe(box.floor.level);
    for (const seat of seats) {
      expect(seat.x).toBeGreaterThan(box.x);
      // A desk at the art scale is about 60 units wide.
      expect(seat.x + 60 * ART_SCALE).toBeLessThan(box.x + box.width);
    }
  });

  it("draws the agents with a problem first and sends the others to the office door", () => {
    const states = ["idle", "working", "failed", "waiting"];
    const agents = Array.from({ length: 20 }, (_, index) => ({ ...agent(`a-${String(index).padStart(2, "0")}`, "analysis", states[index % 4]), room: "infer" }));
    const layout = buildingLayout({ office: { agents, roles: [] }, llmPlane: true, officeEnabled: true });
    const places = agentPlaces(layout, agents);
    const drawn = agents.filter((item) => places[item.id].shown);
    expect(drawn).toHaveLength(DRAWN_DESKS);
    const count = (state) => drawn.filter((item) => item.state === state).length;
    expect([count("failed"), count("waiting"), count("working"), count("idle")]).toEqual([5, 5, 2, 0]);
    // The drawn agents sit in the order of the ids.
    const bySlot = [...drawn].sort((left, right) => places[left.id].slot - places[right.id].slot).map((item) => item.id);
    expect(bySlot).toEqual(drawn.map((item) => item.id).sort());
  });

  it("keeps a drawn agent at its desk when its state changes", () => {
    const agents = Array.from({ length: 8 }, (_, index) => ({ ...agent(`a-${index}`, "analysis", "working"), room: "infer" }));
    const layout = buildingLayout({ office: { agents, roles: [] }, llmPlane: true, officeEnabled: true });
    const before = agentPlaces(layout, agents);
    const changed = agents.map((item, index) => (index === 5 ? { ...item, state: "failed" } : item));
    const after = agentPlaces(layout, changed);
    for (const item of agents) expect(after[item.id].slot).toBe(before[item.id].slot);
  });

  it("walks along the floor, through the stair shaft, and to the new place", () => {
    const agents = [{ id: "a", role: "analysis", state: "working", room: "infer" }, { id: "b", role: "analysis", state: "idle", room: "rest" }];
    const layout = buildingLayout({ office: { agents, roles: [] }, llmPlane: true, officeEnabled: true });
    const places = agentPlaces(layout, agents);
    const route = buildingRoute(layout, places.b, places.a);
    expect(route[0]).toEqual([places.b.x, places.b.y]);
    expect(route[route.length - 1]).toEqual([places.a.x, places.a.y]);
    // The route goes through the shaft on the left of the rooms, one stair point for each floor.
    const inShaft = route.filter(([x]) => x <= ROOMS_LEFT);
    expect(inShaft.length).toBe(2 + (places.a.floor - places.b.floor + 1));
    const sameFloor = buildingRoute(layout, places.b, { ...places.b, zone: "board", x: layout.boardLeft + 30, y: places.b.y + 16 });
    expect(sameFloor.every(([x]) => x > ROOMS_LEFT)).toBe(true);
  });
});
