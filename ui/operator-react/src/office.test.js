import { describe, expect, it } from "vitest";
import {
  buildOfficeLayout,
  describeEvent,
  eventsChangeState,
  mergeLog,
  messageFlights,
  officeAlarms,
  officeApiPath,
  officeKeys,
  officeRoute,
  officeSummary,
  placePeople,
  pointAlong,
  REST_ROOM_ID,
  routeLength,
  SHAFT_RIGHT,
  stairFlights,
} from "./office.js";

const rooms = [
  { id: "orchestrator", name: "Orchestrator office", kind: "office" },
  { id: "task-board", name: "Task board", kind: "office" },
  { id: "infer", name: "Infer", kind: "module" },
  { id: "interaction", name: "Interaction", kind: "module" },
  { id: "room:Hands", name: "Hands", kind: "plane" },
  ...Array.from({ length: 6 }, (_, index) => ({ id: `agent:agent-${index + 1}`, name: `agent-${index + 1}`, kind: "agent" })),
];

describe("office view model", () => {
  it("builds floors from the top with one shared Rest room and Infer in the basement", () => {
    const layout = buildOfficeLayout(rooms);
    expect(layout.floors.map((floor) => floor.name)).toEqual(["Management", "Modules", "Plane rooms", "Machine hall"]);
    expect(layout.floors[0].rooms.map((room) => room.id)).toEqual([REST_ROOM_ID, "orchestrator", "task-board"]);
    expect(layout.floors[0].rooms[0].width).toBeCloseTo(layout.floors[0].rooms[1].width * 2);
    expect(layout.floors[3].basement).toBe(true);
    expect(layout.floors[3].rooms.map((room) => room.id)).toEqual(["infer"]);
    expect(layout.roomsById["agent:agent-4"]).toBe(layout.roomsById[REST_ROOM_ID]);
    for (const room of Object.values(layout.roomsById)) {
      expect(room.x + room.width).toBeLessThanOrEqual(layout.width);
      expect(room.y + room.height).toBeLessThanOrEqual(layout.height);
    }
    expect(buildOfficeLayout([]).floors.map((floor) => floor.rooms.map((room) => room.id))).toEqual([[REST_ROOM_ID]]);
    expect(stairFlights(layout)).toHaveLength(3);
  });

  it("places free agents in the Rest room and unknown rooms there too", () => {
    const layout = buildOfficeLayout(rooms);
    const positions = placePeople(
      layout,
      [
        { id: "agent-1", room: "infer" },
        { id: "agent-2", room: "infer" },
        { id: "agent-3", room: "room:Missing" },
        { id: "agent-4", room: "agent:agent-4" },
      ],
      { room: "orchestrator" },
    );
    expect(positions.orchestrator.room).toBe("orchestrator");
    expect(positions["agent-1"].room).toBe("infer");
    expect(positions["agent-2"].x).toBeGreaterThan(positions["agent-1"].x);
    expect(positions["agent-3"].room).toBe(REST_ROOM_ID);
    expect(positions["agent-4"].room).toBe(REST_ROOM_ID);
    const infer = layout.roomsById.infer;
    expect(positions["agent-1"].x).toBeGreaterThan(infer.x);
    expect(positions["agent-1"].y).toBe(layout.floors[infer.floor].level);
  });

  it("walks along the floor, down the stairs, and along the next floor", () => {
    const layout = buildOfficeLayout(rooms);
    const start = placePeople(layout, [{ id: "agent-1", room: "agent:agent-1" }], {})["agent-1"];
    const target = placePeople(layout, [{ id: "agent-1", room: "infer" }], {})["agent-1"];
    const route = officeRoute(layout, start, target);
    expect(route[0]).toEqual([start.x, layout.floors[0].level]);
    expect(route.at(-1)).toEqual([target.x, layout.floors[3].level]);
    expect(route.filter(([x]) => x < SHAFT_RIGHT)).toHaveLength(4);
    const length = routeLength(route);
    expect(pointAlong(route, 0)).toMatchObject({ x: route[0][0], y: route[0][1], done: false });
    expect(pointAlong(route, length + 5)).toMatchObject({ x: target.x, done: true });
    expect(officeRoute(layout, start, { ...start, x: start.x + 40 })).toHaveLength(2);
  });

  it("lights office alarms and hangs keys", () => {
    const state = {
      goals: [{ id: "goal-2", state: "needs_input" }],
      approvals: [{ id: "approval-1", kind: "action", state: "pending" }, { id: "approval-2", kind: "role", state: "pending" }],
    };
    const tones = Object.fromEntries(officeAlarms(state, [{ seq: 1, kind: "loop", payload: { agents: ["agent-1", "agent-2"] } }]).map((alarm) => [alarm.key, alarm.tone]));
    expect(tones).toEqual({ permit: "red", question: "amber", role: "amber", loop: "red", lease: "off" });
    const oldLoop = [{ seq: 1, kind: "loop", payload: {} }, ...Array.from({ length: 20 }, (_, index) => ({ seq: index + 2, kind: "message" }))];
    expect(officeAlarms({}, oldLoop).find((alarm) => alarm.key === "loop").tone).toBe("off");
    const layout = buildOfficeLayout(rooms);
    const agents = [{ id: "agent-1", role: "researcher", state: "idle", room: "agent:agent-1" }, { id: "agent-2", role: "writer", state: "working", room: "room:Hands" }];
    const keys = officeKeys(layout, agents, placePeople(layout, agents, {}));
    expect(keys.map((key) => [key.id, key.home, key.where])).toEqual([["agent-1", true, "Rest room"], ["agent-2", false, "Hands"]]);
  });

  it("makes message flights between people, roles and the user", () => {
    const layout = buildOfficeLayout(rooms);
    const agents = [{ id: "agent-1", role: "researcher", room: "infer" }, { id: "agent-2", role: "writer", room: "task-board" }];
    const positions = placePeople(layout, agents, { room: "orchestrator" });
    const flights = messageFlights(
      [
        { seq: 1, kind: "message", payload: { from: "agent-1", to: "writer", kind: "handoff" } },
        { seq: 2, kind: "message", payload: { from: "agent-2", to: "user", kind: "question" } },
        { seq: 3, kind: "agent", payload: { id: "agent-1", room: "infer" } },
      ],
      positions,
      agents,
      layout,
    );
    expect(flights.map((flight) => flight.id)).toEqual([1, 2]);
    expect(flights[0].to).toEqual({ x: positions["agent-2"].x, y: positions["agent-2"].y - 26 });
    expect(flights[1].to).toEqual({ x: positions.orchestrator.x, y: positions.orchestrator.y - 26 });
    expect(flights[1].kind).toBe("question");
  });

  it("describes log events and keeps the newest entries", () => {
    expect(describeEvent({ kind: "action", payload: { agent_id: "agent-1", tool: "device_action", state: "refused", reason: "not permitted" } }).tone).toBe("danger");
    expect(describeEvent({ kind: "goal", payload: { id: "goal-1", state: "needs_input", question: "Which room?" } })).toMatchObject({ tone: "attention", text: "needs_input — Which room?" });
    expect(describeEvent({ kind: "loop", payload: { agents: ["agent-1", "agent-2"], messages: 9 } }).text).toContain("agent-1 ↔ agent-2 sent 9 messages");
    expect(describeEvent({ kind: "agent", payload: {} })).toBeNull();
    const log = mergeLog(
      [{ seq: 2, kind: "message" }],
      [{ seq: 2, kind: "message" }, { seq: 1, kind: "goal" }, { seq: 3, kind: "agent" }, { seq: 4, kind: "action" }],
      2,
    );
    expect(log.map((entry) => entry.seq)).toEqual([2, 4]);
    expect(eventsChangeState([{ kind: "message" }])).toBe(false);
    expect(eventsChangeState([{ kind: "message" }, { kind: "task" }])).toBe(true);
  });

  it("builds API paths and the summary", () => {
    expect(officeApiPath("maglev service")).toBe("/api/v1/planes/maglev%20service/office");
    expect(officeApiPath("alpha", "goals/goal-1/answer")).toBe("/api/v1/planes/alpha/office/goals/goal-1/answer");
    expect(
      officeSummary({
        agents: [{}, {}],
        active_workers: 1,
        goals: [{ state: "running" }, { state: "done" }, { state: "needs_input" }],
        approvals: [{ state: "pending" }, { state: "approved" }],
      }),
    ).toEqual({ agents: 2, activeWorkers: 1, runningGoals: 2, waitingApprovals: 1 });
  });
});
