import { describe, expect, it } from "vitest";
import {
  buildOfficeLayout,
  describeEvent,
  eventsChangeState,
  mergeLog,
  messageFlights,
  officeApiPath,
  officeSummary,
  placePeople,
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
  it("builds floors from the top and splits agent rooms", () => {
    const layout = buildOfficeLayout(rooms);
    expect(layout.floors.map((floor) => floor.name)).toEqual(["Management", "Modules", "Plane rooms", "Agents 1", "Agents 2"]);
    expect(layout.floors[3].rooms).toHaveLength(5);
    expect(layout.floors[4].rooms).toHaveLength(1);
    for (const room of Object.values(layout.roomsById)) {
      expect(room.x + room.width).toBeLessThanOrEqual(layout.width);
      expect(room.y + room.height).toBeLessThanOrEqual(layout.height);
    }
    expect(buildOfficeLayout([]).floors).toEqual([]);
  });

  it("places people in their rooms and sends unknown rooms to the task board", () => {
    const layout = buildOfficeLayout(rooms);
    const positions = placePeople(
      layout,
      [
        { id: "agent-1", room: "infer" },
        { id: "agent-2", room: "infer" },
        { id: "agent-3", room: "room:Missing" },
      ],
      { room: "orchestrator" },
    );
    expect(positions.orchestrator.room).toBe("orchestrator");
    expect(positions["agent-1"].room).toBe("infer");
    expect(positions["agent-2"].x).toBeGreaterThan(positions["agent-1"].x);
    expect(positions["agent-3"].room).toBe("task-board");
    const infer = layout.roomsById.infer;
    expect(positions["agent-1"].x).toBeGreaterThan(infer.x);
    expect(positions["agent-1"].y).toBeLessThan(infer.y + infer.height);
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
    expect(flights[0].to).toEqual(positions["agent-2"]);
    expect(flights[1].to).toEqual(positions.orchestrator);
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
