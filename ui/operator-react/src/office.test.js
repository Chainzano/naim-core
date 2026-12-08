import { describe, expect, it } from "vitest";
import {
  buildOfficeLayout,
  cardTime,
  describeEvent,
  formatSpan,
  parseGoalResult,
  resultFields,
  goalCard,
  eventsChangeState,
  HANDS_ROOM_ID,
  KNOWLEDGE_ROOM_ID,
  mergeLog,
  officeAlarms,
  officeApiPath,
  applicationTurns,
  officeKeys,
  agentName,
  officeRoute,
  rolePriorities,
  roleColor,
  roleColors,
  OTHER_ROLE_COLOR,
  STOPPED_ROLE_COLOR,
  officeSummary,
  placePeople,
  pointAlong,
  REST_ROOM_ID,
  routeLength,
  SHAFT_RIGHT,
  stairFlights,
  TASK_BOARD_CARDS,
  taskBoardCards,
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
  it("builds the floors from the top: management, knowledge, work offices, Hands", () => {
    const layout = buildOfficeLayout(rooms, 6);
    expect(layout.floors.map((floor) => floor.name)).toEqual(["Management", "Knowledge", "Work offices", "Hands"]);
    expect(layout.floors[0].rooms.map((room) => room.id)).toEqual(["task-board", REST_ROOM_ID, "orchestrator"]);
    expect(layout.floors[0].rooms[1].width).toBeCloseTo(layout.floors[0].rooms[0].width * 2);
    expect(layout.floors[1].rooms.map((room) => room.id)).toEqual([KNOWLEDGE_ROOM_ID, "skills", "interaction"]);
    expect(layout.floors[1].rooms[0].name).toBe("Knowledge Vault");
    expect(layout.floors[2].rooms.map((room) => room.id)).toEqual(["work-1", "work-2", "work-3"]);
    expect(layout.floors[3].rooms.map((room) => room.id)).toEqual(["room:Hands"]);
    expect(layout.desks).toHaveLength(6);
    expect(layout.roomsById.infer.name).toBe("Work offices");
    expect(layout.roomsById.orchestrator.seats).toHaveLength(1);
    expect(layout.roomsById[REST_ROOM_ID].seats.map((seat) => seat.activity)).toEqual(["sofa", "sofa", "coffee", "cooler", "idle", "idle"]);
    expect(buildOfficeLayout(rooms).desks).toHaveLength(2);
    expect(layout.roomsById["agent:agent-4"]).toBe(layout.roomsById[REST_ROOM_ID]);
    for (const room of Object.values(layout.roomsById)) {
      expect(room.x + room.width).toBeLessThanOrEqual(layout.width);
      expect(room.y + room.height).toBeLessThanOrEqual(layout.height);
    }
    // The building has the same floors without office rooms; other modules get their own floor.
    expect(buildOfficeLayout([]).floors.map((floor) => floor.rooms.map((room) => room.id))).toEqual([
      ["task-board", REST_ROOM_ID, "orchestrator"],
      [KNOWLEDGE_ROOM_ID, "skills", "interaction"],
      ["work-1"],
      [HANDS_ROOM_ID],
    ]);
    const extra = buildOfficeLayout([...rooms, { id: "voice", name: "Voice", kind: "module" }, { id: "room:Lab", name: "Lab", kind: "plane" }]);
    expect(extra.floors.map((floor) => floor.name)).toEqual(["Management", "Knowledge", "Modules", "Work offices", "Hands"]);
    expect(extra.floors[4].rooms.map((room) => room.id)).toEqual(["room:Hands", "room:Lab"]);
    expect(stairFlights(layout)).toHaveLength(3);
  });

  it("puts one card on the task board for each task, at most nine, oldest first", () => {
    expect(taskBoardCards()).toEqual([]);
    expect(taskBoardCards([{ id: "t1", state: "leased" }, { id: "t2" }])).toEqual([
      { id: "t1", state: "leased" },
      { id: "t2", state: "ready" },
    ]);
    // A closed task of a running goal gets no card.
    expect(taskBoardCards([{ id: "t1", state: "done" }, { id: "t2", state: "cancelled" }, { id: "t3", state: "ready" }])).toEqual([
      { id: "t3", state: "ready" },
    ]);
    const tasks = Array.from({ length: 12 }, (_, index) => ({ id: `t${12 - index}`, state: "ready", created_at: 12 - index }));
    const cards = taskBoardCards(tasks);
    expect(TASK_BOARD_CARDS).toBe(9);
    expect(cards).toHaveLength(9);
    // A newer task gets no card when the board is full.
    expect(cards.map((card) => card.id)).toEqual(["t1", "t2", "t3", "t4", "t5", "t6", "t7", "t8", "t9"]);
  });

  it("seats model calls at desks and free agents in the Rest room", () => {
    const layout = buildOfficeLayout(rooms, 4);
    const positions = placePeople(
      layout,
      [
        { id: "agent-1", room: "infer" },
        { id: "agent-2", room: "room:Missing" },
        { id: "agent-3", room: "infer" },
        { id: "agent-4", room: "agent:agent-4" },
      ],
      { room: "infer" },
    );
    expect(positions.orchestrator).toMatchObject({ room: "orchestrator", pose: "sit", activity: "desk", seat: "orchestrator:0" });
    expect(positions["agent-1"]).toMatchObject({ room: "work-1", pose: "sit", activity: "desk", seat: "work-1:0" });
    expect(positions["agent-3"]).toMatchObject({ room: "work-2", seat: "work-2:0" });
    expect(positions["agent-1"].y).toBe(layout.floors[2].level);
    expect(positions["agent-2"]).toMatchObject({ room: REST_ROOM_ID, pose: "sit", activity: "sofa" });
    expect(positions["agent-4"]).toMatchObject({ room: REST_ROOM_ID, pose: "sit", activity: "sofa" });
    expect(positions["agent-4"].x).toBeGreaterThan(positions["agent-2"].x);
    expect(placePeople(layout, [], { room: "task-board" }).orchestrator).toMatchObject({ room: "task-board", pose: "stand" });
  });

  it("gives free agents the Rest room places and counts the others", () => {
    const layout = buildOfficeLayout(rooms, 8);
    const agents = Array.from({ length: 8 }, (_, index) => ({ id: `agent-${index + 1}`, room: `agent:agent-${index + 1}` }));
    const positions = placePeople(layout, agents, {});
    expect(agents.map((agent) => positions[agent.id].activity)).toEqual(["sofa", "sofa", "coffee", "cooler", "idle", "idle", "idle", "idle"]);
    expect(agents.map((agent) => Boolean(positions[agent.id].hidden))).toEqual([false, false, false, false, false, false, true, true]);
    const rest = layout.roomsById[REST_ROOM_ID];
    for (const agent of agents) {
      expect(positions[agent.id].x).toBeGreaterThan(rest.x);
      expect(positions[agent.id].x).toBeLessThan(rest.x + rest.width);
    }
  });

  it("keeps all drawn people inside the walls of their rooms and counts the others", () => {
    const layout = buildOfficeLayout(rooms, 2);
    const agents = [
      ...Array.from({ length: 200 }, (_, index) => ({ id: `free-${index}`, room: `agent:free-${index}` })),
      ...Array.from({ length: 30 }, (_, index) => ({ id: `board-${index}`, room: "task-board" })),
      ...Array.from({ length: 40 }, (_, index) => ({ id: `reader-${index}`, room: "knowledge" })),
    ];
    const positions = placePeople(layout, agents, {});
    for (const roomId of [REST_ROOM_ID, "task-board", "knowledge"]) {
      const room = layout.roomsById[roomId];
      const inRoom = Object.values(positions).filter((place) => place.room === roomId);
      const shown = inRoom.filter((place) => !place.hidden).map((place) => place.x).sort((a, b) => a - b);
      expect(shown.length).toBeGreaterThan(0);
      expect(inRoom.length - shown.length).toBeGreaterThan(0);
      for (const x of shown) {
        expect(x).toBeGreaterThan(room.x + 10);
        expect(x).toBeLessThan(room.x + room.width - 10);
      }
      // The people do not cover the names of each other.
      shown.slice(1).forEach((x, index) => expect(x - shown[index]).toBeGreaterThanOrEqual(32));
    }
    expect(positions["free-0"].hidden).toBeUndefined();
    expect(positions["free-199"]).toMatchObject({ room: REST_ROOM_ID, hidden: true });
  });

  it("walks along the floor, down the stairs, and along the next floor", () => {
    const layout = buildOfficeLayout(rooms, 2);
    const start = placePeople(layout, [{ id: "agent-1", room: "agent:agent-1" }], {})["agent-1"];
    const target = placePeople(layout, [{ id: "agent-1", room: "infer" }], {})["agent-1"];
    const route = officeRoute(layout, start, target);
    expect(route[0]).toEqual([start.x, layout.floors[0].level]);
    expect(route.at(-1)).toEqual([target.x, layout.floors[2].level]);
    expect(route.filter(([x]) => x < SHAFT_RIGHT)).toHaveLength(3);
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
    const agents = [
      { id: "agent-1", role: "researcher", state: "idle", room: "agent:agent-1" },
      { id: "agent-2", role: "writer", state: "working", room: "room:Hands" },
      { id: "agent-3", role: "reviewer", state: "working", room: "infer" },
    ];
    const keys = officeKeys(layout, agents, placePeople(layout, agents, {}));
    expect(keys.map((key) => [key.id, key.home, key.where])).toEqual([["agent-1", true, "Rest room"], ["agent-2", false, "Hands"], ["agent-3", false, "Work office 1"]]);
    const priorities = rolePriorities([{ name: "researcher", priority: 0 }, { name: "writer" }]);
    expect(officeKeys(layout, agents, placePeople(layout, agents, {}), priorities).map((key) => key.priority)).toEqual([0, 100, 100]);
  });

  it("names an agent only by a ready profile", () => {
    expect(agentName({ profile_state: "ready", profile: { name: "Mia" } })).toBe("Mia");
    expect(agentName({ profile_state: "pending", profile: null, profile_text: "Mia" })).toBe("");
    expect(agentName({ id: "agent-1" })).toBe("");
  });

  it("gives the roles of the office their own colors", () => {
    const colors = roleColors([
      { name: "researcher", priority: 100 },
      { name: "action", priority: 10 },
      { name: "analysis", priority: 0 },
      { name: "reviewer" },
    ]);
    expect(Object.keys(colors)).toEqual(["analysis", "action", "researcher", "reviewer"]);
    expect(new Set(Object.values(colors)).size).toBe(4);
    expect(roleColor(colors, "analysis", "working")).toBe(colors.analysis);
    expect(roleColor(colors, "analysis", "stopped")).toBe(STOPPED_ROLE_COLOR);
    expect(roleColor(colors, "gone", "idle")).toBe(OTHER_ROLE_COLOR);
    expect(roleColors()).toEqual({});
  });

  it("orders application turns like the task board", () => {
    const priorities = rolePriorities([{ name: "classifier", priority: 0 }, { name: "planner", priority: 5 }]);
    const turns = applicationTurns(
      [
        { id: "task-1", kind: "app", role: "planner", title: "Plan", state: "ready", created_at: 1 },
        { id: "task-2", kind: "app", role: "classifier", title: "Classify", state: "ready", created_at: 2 },
        { id: "task-3", kind: "app", role: "planner", title: "Run", state: "leased", owner: "agent-2", created_at: 3 },
        { id: "task-4", kind: "app", role: "planner", title: "Old", state: "done", created_at: 0 },
        { id: "task-5", kind: "goal", role: "planner", title: "Goal task", state: "ready", created_at: 0 },
      ],
      priorities,
    );
    expect(turns.map((turn) => [turn.id, turn.priority])).toEqual([["task-3", 5], ["task-2", 0], ["task-1", 5]]);
    expect(turns[0].origin).toBe("app");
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

  it("makes the time card of a goal", () => {
    // The office wrote the card.
    expect(
      goalCard({ id: "goal-1", text: "SampleApp sampleapp.event-pattern.admission (analysis-1)", card_state: "ready", card_title: "Check the new event pattern", card_summary: "Decide if the pattern goes to the library." }),
    ).toEqual({ title: "Check the new event pattern", summary: "Decide if the pattern goes to the library.", writing: false });
    // The office still writes the card: the first line of the text, no summary yet.
    expect(goalCard({ id: "goal-2", text: "SampleApp sampleapp.streaming-risk-assessment (analysis-2)\nmore", card_state: "pending" })).toEqual({
      title: "SampleApp sampleapp.streaming-risk-assessment (analysis-2)",
      summary: "",
      writing: true,
    });
    // A goal of an older office or a failed card: the text is the summary.
    const old = goalCard({ id: "goal-3", text: "Collect the weather\nfor  tomorrow.", card_state: "" });
    expect(old).toEqual({ title: "Collect the weather", summary: "Collect the weather for tomorrow.", writing: false });
    expect(goalCard({ id: "goal-4", text: "Short goal", card_state: "failed" })).toEqual({ title: "Short goal", summary: "", writing: false });
    expect(goalCard({ id: "goal-5", text: "" }).title).toBe("goal-5");
    const long = goalCard({ id: "goal-6", text: "x".repeat(500) });
    expect(long.title).toHaveLength(80);
    expect(long.summary).toHaveLength(200);
  });

  it("formats the punch time of a card", () => {
    const ms = Date.UTC(2026, 11, 8, 14, 5, 9);
    const time = cardTime(ms);
    expect(time.time).toMatch(/^\d{2}:\d{2}$/);
    expect(time.day).toMatch(/^\d{2} \w{3}$/);
    expect(time.iso).toBe("2026-12-08T14:05:09.000Z");
    expect(time.full).toContain("2026");
    expect(cardTime(0)).toEqual({ time: "--:--", day: "", full: "", iso: "" });
    expect(cardTime(undefined).time).toBe("--:--");
  });
});

describe("goal result", () => {
  const analysis = {
    aggregate_interval_seconds: 3600,
    confidence: 0.92,
    contradicting_event_ids: [],
    disposition: "aggregate",
    policy_ttl_seconds: 86400,
    reason: "Node inventory MODIFIED events for sampleapp-worker nodes are routine cluster housekeeping over ten days, with no operational degradation.",
    signal_role: "routine",
    supporting_event_ids: ["evt-1", "evt-2"],
  };

  it("parses a JSON object or a fenced JSON block, and nothing else", () => {
    expect(parseGoalResult(JSON.stringify(analysis))).toEqual(analysis);
    expect(parseGoalResult("```json\n{\"a\": 1}\n```")).toEqual({ a: 1 });
    expect(parseGoalResult(" [1, 2] ")).toEqual([1, 2]);
    expect(parseGoalResult("## Answer\n\nAll good.")).toBeNull();
    expect(parseGoalResult("{not json")).toBeNull();
    expect(parseGoalResult("42")).toBeNull();
    expect(parseGoalResult("")).toBeNull();
  });

  it("names and formats the fields of an analysis", () => {
    const fields = resultFields(analysis);
    expect(fields.map((field) => [field.kind, field.label, field.text ?? field.items])).toEqual([
      ["value", "Aggregate interval", "1 h"],
      ["value", "Confidence", "92%"],
      ["value", "Disposition", "aggregate"],
      ["value", "Policy TTL", "1 day"],
      ["value", "Signal role", "routine"],
      ["text", "Reason", analysis.reason],
      ["ids", "Contradicting event IDs", []],
      ["ids", "Supporting event IDs", ["evt-1", "evt-2"]],
    ]);
  });

  it("keeps nested records, lists and plain values", () => {
    const fields = resultFields({ ok: true, count: 12000, note: null, steps: [{ name: "a" }], tags: ["x"], owner: { name: "sampleapp" }, latencyMs: 1500 });
    expect(fields.map((field) => [field.kind, field.label])).toEqual([
      ["value", "Ok"], ["value", "Count"], ["value", "Note"], ["value", "Latency"],
      ["list", "Tags"], ["groups", "Steps"], ["group", "Owner"],
    ]);
    expect(fields.find((field) => field.key === "ok").text).toBe("yes");
    expect(fields.find((field) => field.key === "count").text).toBe("12,000");
    expect(fields.find((field) => field.key === "note").text).toBe("—");
    expect(fields.find((field) => field.key === "latencyMs").text).toBe("2 s");
    expect(resultFields([1, 2])).toEqual([]);
  });

  it("writes time spans", () => {
    expect(formatSpan(450)).toBe("450 ms");
    expect(formatSpan(45000)).toBe("45 s");
    expect(formatSpan(5400000)).toBe("1 h 30 min");
    expect(formatSpan(2 * 86400000)).toBe("2 days");
    expect(formatSpan(90000000)).toBe("1 day 1 h");
  });
});
