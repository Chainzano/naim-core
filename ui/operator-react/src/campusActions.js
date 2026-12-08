// Bulk actions of the campus: the inbox groups, the rules of the plane
// policy, the rollout waves of the order desk and the work order of a plane.

import { agentOffice } from "./office.js";

export const INBOX_PATH = "/api/v1/campus/inbox";
export const ROLLOUTS_PATH = "/api/v1/campus/rollouts";

export function inboxPath(district = "") {
  return district ? `${INBOX_PATH}?district=${encodeURIComponent(district)}` : INBOX_PATH;
}

// Permits of one kind of action and questions with one text, the largest group first.
export function groupInbox(items = []) {
  const permits = new Map();
  const questions = new Map();
  for (const item of items) {
    if (item.kind === "approval") {
      const tool = item.approval_kind === "role" ? "" : item.tool || "";
      const risk = item.approval_kind === "action" && item.risk === "normal" ? "normal" : "high";
      const key = `${item.approval_kind}:${tool}:${risk}`;
      const group = permits.get(key) || { key, approvalKind: item.approval_kind, tool, risk, items: [] };
      group.items.push(item);
      permits.set(key, group);
    } else if (item.kind === "question") {
      const text = String(item.text || "").trim();
      const key = `question:${text.toLowerCase()}`;
      const group = questions.get(key) || { key, text, items: [] };
      group.items.push(item);
      questions.set(key, group);
    }
  }
  const bySize = (left, right) => right.items.length - left.items.length || left.key.localeCompare(right.key);
  return { permits: [...permits.values()].sort(bySize), questions: [...questions.values()].sort(bySize) };
}

function argumentText(value) {
  return typeof value === "string" ? value : JSON.stringify(value);
}

// The values of each argument in a group of permits, for the rule form.
export function ruleOptions(items = []) {
  const options = new Map();
  for (const item of items) {
    for (const [name, value] of Object.entries(item.arguments || {})) {
      const values = options.get(name) || new Set();
      values.add(argumentText(value));
      options.set(name, values);
    }
  }
  return [...options.entries()]
    .map(([name, values]) => ({ name, values: [...values].sort() }))
    .sort((left, right) => left.name.localeCompare(right.name));
}

// A rule of office.policies.dangerous.allow: the tool and, for each chosen
// argument, its allowed values.
export function buildRule(tool, chosen = {}) {
  const args = {};
  for (const [name, values] of Object.entries(chosen)) {
    const list = [...new Set(values)].filter((value) => value !== "").sort();
    if (list.length) args[name] = list;
  }
  return { tool, arguments: args };
}

// The same match as the office and the controller.
export function ruleMatches(rule, item) {
  if (!rule || item?.approval_kind !== "action" || rule.tool !== item.tool) return false;
  const args = item.arguments || {};
  return Object.entries(rule.arguments || {}).every(
    ([name, allowed]) => name in args && allowed.includes(argumentText(args[name])),
  );
}

function sameRule(left, right) {
  return left?.tool === right?.tool && JSON.stringify(left?.arguments || {}) === JSON.stringify(right?.arguments || {});
}

// The dangerous.allow list of a plane with the rule. Null when the list has it.
export function allowListWithRule(office, rule) {
  const allow = office?.policies?.dangerous?.allow || [];
  if (allow.some((entry) => sameRule(normalizeRule(entry), rule))) return null;
  return [...allow, rule];
}

function normalizeRule(rule) {
  return buildRule(rule?.tool, rule?.arguments || {});
}

// The sizes of the waves: the server sends ceil(total * percent / 100) planes in each wave.
export function waveSizes(total, percent) {
  const size = Math.max(1, Math.ceil((total * percent) / 100));
  const sizes = [];
  for (let left = total; left > 0; left -= size) sizes.push(Math.min(size, left));
  return sizes;
}

export function rolloutPath(id = "", action = "") {
  if (!id) return ROLLOUTS_PATH;
  return `${ROLLOUTS_PATH}/${encodeURIComponent(id)}/${action}`;
}

export const ACTIVE_ROLLOUT_STATES = new Set(["running", "paused"]);

// The work order of a plane: the target agents of each role (0 = the office
// starts agents when tasks wait) and two limits.
export function workOrderBase(desiredOffice = {}, officeRoles = []) {
  const desired = new Map((desiredOffice.roles || []).map((role) => [role.name, role]));
  const names = [];
  for (const role of officeRoles) if (role.approved !== 0 && role.approved !== -1 && !names.includes(role.name)) names.push(role.name);
  for (const role of desiredOffice.roles || []) if (!names.includes(role.name)) names.push(role.name);
  const limits = desiredOffice.limits || {};
  return {
    agents: Object.fromEntries(names.map((name) => [name, Number(desired.get(name)?.agents) || 0])),
    maxAgents: Number(limits.max_agents) || 8,
    maxActiveWorkers: Number(limits.max_active_workers) || 4,
  };
}

export function workOrderProblems(order) {
  const fixed = Object.values(order.agents).reduce((total, value) => total + value, 0);
  const problems = [];
  if (fixed > order.maxAgents) problems.push(`The fixed agents (${fixed}) exceed the agent limit (${order.maxAgents}).`);
  if (order.maxActiveWorkers > order.maxAgents) problems.push("The worker limit must not exceed the agent limit.");
  return problems;
}

export function workOrderChanged(base, order) {
  return base.maxAgents !== order.maxAgents || base.maxActiveWorkers !== order.maxActiveWorkers ||
    Object.keys(order.agents).some((name) => (base.agents[name] || 0) !== order.agents[name]);
}

// The office part of the PATCH body. Lists replace the whole list, so the
// roles go whole; a role of the office that the desired state does not have
// gets its prompt, tools and priority from the office.
export function workOrderPatch(desiredOffice = {}, officeRoles = [], order) {
  const tools = new Set(Object.keys(desiredOffice.tools || {}));
  const byName = new Map(officeRoles.map((role) => [role.name, role]));
  const roles = (desiredOffice.roles || []).map((role) => ({ ...role }));
  for (const role of roles) {
    const target = order.agents[role.name] || 0;
    if (target > 0) role.agents = target;
    else delete role.agents;
  }
  for (const [name, target] of Object.entries(order.agents)) {
    if (target <= 0 || roles.some((role) => role.name === name)) continue;
    const source = byName.get(name) || {};
    const role = { name, prompt: source.prompt || `You are the ${name} of the office.`, tools: (source.tools || []).filter((tool) => tools.has(tool)), agents: target };
    if (Number.isInteger(source.priority) && source.priority !== 100) role.priority = source.priority;
    roles.push(role);
  }
  return { office: { roles, limits: { max_agents: order.maxAgents, max_active_workers: order.maxActiveWorkers } } };
}

// What the work order changes in the building: new agents (outlines) and
// agents that leave (dashed), for each role with a fixed target.
export function workOrderDiff(agents = [], order) {
  // An agent counts in its home role: a universal agent at work on a task of
  // a role is not an agent of that role.
  const now = new Map();
  for (const agent of agents) {
    const role = agentOffice(agent);
    now.set(role, (now.get(role) || 0) + 1);
  }
  const diff = {};
  for (const [role, target] of Object.entries(order?.agents || {})) {
    if (target <= 0) continue;
    const current = now.get(role) || 0;
    diff[role] = { now: current, target, added: Math.max(0, target - current), removed: Math.max(0, current - target) };
  }
  return diff;
}
