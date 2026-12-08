import { describe, expect, it } from "vitest";
import {
  allowListWithRule,
  buildRule,
  groupInbox,
  inboxPath,
  ruleMatches,
  ruleOptions,
  waveSizes,
  workOrderBase,
  workOrderChanged,
  workOrderDiff,
  workOrderPatch,
  workOrderProblems,
} from "./campusActions.js";

const permit = (plane, id, tool, risk, args = {}, kind = "action") => ({ plane, id, kind: "approval", approval_kind: kind, tool, risk, arguments: args, text: `${tool} on ${plane}` });

describe("campus inbox groups", () => {
  it("groups permits by kind, tool and risk and questions by text", () => {
    const groups = groupInbox([
      permit("a", "p1", "restart", "normal"),
      permit("b", "p2", "restart", "normal"),
      permit("a", "p3", "file_delete", "high", { path: "/tmp" }),
      permit("c", "p4", "", "high", {}, "role"),
      { plane: "a", id: "g1", kind: "question", text: "Which source? " },
      { plane: "b", id: "g2", kind: "question", text: "which source?" },
    ]);
    expect(groups.permits.map((group) => [group.key, group.items.length])).toEqual([
      ["action:restart:normal", 2],
      ["action:file_delete:high", 1],
      ["role::high", 1],
    ]);
    expect(groups.questions).toHaveLength(1);
    expect(groups.questions[0].items.map((item) => item.id)).toEqual(["g1", "g2"]);
  });

  it("builds the inbox path of a district", () => {
    expect(inboxPath()).toBe("/api/v1/campus/inbox");
    expect(inboxPath("DemoApp AI")).toBe("/api/v1/campus/inbox?district=DemoApp%20AI");
  });
});

describe("campus rules", () => {
  const items = [
    permit("a", "p1", "file_delete", "high", { path: "/tmp/a", force: true }),
    permit("b", "p2", "file_delete", "high", { path: "/tmp/b", force: true }),
  ];
  it("offers the values of each argument and matches like the server", () => {
    expect(ruleOptions(items)).toEqual([
      { name: "force", values: ["true"] },
      { name: "path", values: ["/tmp/a", "/tmp/b"] },
    ]);
    const rule = buildRule("file_delete", { path: ["/tmp/a"], force: [] });
    expect(rule).toEqual({ tool: "file_delete", arguments: { path: ["/tmp/a"] } });
    expect(ruleMatches(rule, items[0])).toBe(true);
    expect(ruleMatches(rule, items[1])).toBe(false);
    expect(ruleMatches(buildRule("file_delete", { force: ["true"] }), items[1])).toBe(true);
    expect(ruleMatches(rule, { ...items[0], approval_kind: "role" })).toBe(false);
  });
  it("adds a rule to the policy only once", () => {
    const rule = buildRule("file_delete", { path: ["/tmp/a"] });
    expect(allowListWithRule({}, rule)).toEqual([rule]);
    expect(allowListWithRule({ policies: { dangerous: { allow: [{ tool: "file_delete", arguments: { path: ["/tmp/a"] } }] } } }, rule)).toBeNull();
  });
});

describe("rollout waves", () => {
  it("splits the planes in waves like the controller", () => {
    expect(waveSizes(25, 10)).toEqual([3, 3, 3, 3, 3, 3, 3, 3, 1]);
    expect(waveSizes(4, 100)).toEqual([4]);
    expect(waveSizes(5, 10)).toEqual([1, 1, 1, 1, 1]);
  });
});

describe("work order", () => {
  const desired = {
    tools: { search: {}, file_delete: {} },
    limits: { max_agents: 6, max_active_workers: 4 },
    roles: [{ name: "operator", prompt: "Run actions.", tools: ["file_delete"], agents: 2 }],
  };
  const officeRoles = [
    { name: "researcher", prompt: "Find facts.", tools: ["search", "browse"], priority: 100, approved: 1 },
    { name: "operator", prompt: "Run actions.", tools: ["file_delete"], priority: 0, approved: 1 },
    { name: "spy", prompt: "x", tools: [], approved: 0 },
  ];
  it("starts from the desired state and the approved roles of the office", () => {
    const base = workOrderBase(desired, officeRoles);
    expect(base).toEqual({ agents: { researcher: 0, operator: 2 }, maxAgents: 6, maxActiveWorkers: 4 });
    expect(workOrderChanged(base, base)).toBe(false);
  });
  it("finds the limits that the validator refuses", () => {
    expect(workOrderProblems({ agents: { a: 4, b: 3 }, maxAgents: 6, maxActiveWorkers: 7 })).toHaveLength(2);
    expect(workOrderProblems({ agents: { a: 4 }, maxAgents: 6, maxActiveWorkers: 4 })).toEqual([]);
  });
  it("sends the whole role list with the new fixed agents", () => {
    const order = { agents: { researcher: 3, operator: 0 }, maxAgents: 8, maxActiveWorkers: 4 };
    expect(workOrderPatch(desired, officeRoles, order)).toEqual({
      office: {
        roles: [
          { name: "operator", prompt: "Run actions.", tools: ["file_delete"] },
          { name: "researcher", prompt: "Find facts.", tools: ["search"], agents: 3 },
        ],
        limits: { max_agents: 8, max_active_workers: 4 },
      },
    });
  });
  it("shows new agents and agents that leave", () => {
    const agents = [{ role: "operator" }, { role: "operator" }, { role: "operator" }];
    expect(workOrderDiff(agents, { agents: { operator: 1, researcher: 2, writer: 0 } })).toEqual({
      operator: { now: 3, target: 1, added: 0, removed: 2 },
      researcher: { now: 0, target: 2, added: 2, removed: 0 },
    });
  });
  it("does not count a universal agent at work in the role of its task", () => {
    const agents = [{ role: "operator", home_role: "operator" }, { role: "operator", home_role: "universal" }];
    expect(workOrderDiff(agents, { agents: { operator: 1 } })).toEqual({
      operator: { now: 1, target: 1, added: 0, removed: 0 },
    });
  });
});
