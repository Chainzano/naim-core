// The agent office of a plane in the plane editor. The form edits the switch,
// the two agent limits, the roles and the agents (free text of the operator
// about each agent; the office model makes the agent profile from it). It
// keeps the other office fields (image, orchestrator, other limits, tools,
// policies, rooms) as they are, so a save does not remove them.

import { LOWEST_ROLE_PRIORITY as OFFICE_ROLE_LOWEST_PRIORITY } from "../office.js";

export const OFFICE_DEFAULT_MAX_AGENTS = 8;
export const OFFICE_DEFAULT_MAX_ACTIVE_WORKERS = 4;
export const OFFICE_MAX_ROLES = 16;
export const OFFICE_MAX_ROLE_AGENTS = 16;
export const OFFICE_MAX_AGENT_ENTRIES = 16;
export const OFFICE_AGENT_TEXT_LIMIT = 2000;

const ROLE_NAME = /^[a-z0-9][a-z0-9_-]{0,47}$/;

export function newOfficeRole() {
  return { name: "", priority: String(OFFICE_ROLE_LOWEST_PRIORITY), agents: "", prompt: "", tools: [] };
}

// An agent without a role is a universal agent: it takes the tasks of each
// role without fixed agents.
export function newOfficeAgent() {
  return { role: "", text: "" };
}

export function officeFormFields(value) {
  const office = value?.office && typeof value.office === "object" ? value.office : null;
  const limits = office?.limits || {};
  return {
    officeEnabled: Boolean(office?.enabled),
    officeMaxAgents: String(limits.max_agents ?? OFFICE_DEFAULT_MAX_AGENTS),
    officeMaxActiveWorkers: String(limits.max_active_workers ?? OFFICE_DEFAULT_MAX_ACTIVE_WORKERS),
    officeRoles: Array.isArray(office?.roles)
      ? office.roles.map((role) => ({
          name: String(role?.name || ""),
          priority: String(role?.priority ?? OFFICE_ROLE_LOWEST_PRIORITY),
          // Empty: the office starts agents of the role when tasks wait.
          agents: role?.agents == null ? "" : String(role.agents),
          prompt: String(role?.prompt || ""),
          tools: Array.isArray(role?.tools) ? role.tools : [],
        }))
      : [],
    officeAgents: Array.isArray(office?.agents)
      ? office.agents.map((agent) => ({ role: String(agent?.role || ""), text: String(agent?.text || "") }))
      : [],
    officeConfig: office || {},
  };
}

function wholeNumber(text) {
  const value = String(text ?? "").trim();
  return /^\d+$/.test(value) ? Number(value) : null;
}

// The office object of the desired state, or null when the plane has none.
export function buildOfficeDesiredState(form) {
  const config = form?.officeConfig || {};
  if (form?.planeMode !== "llm" || (!form?.officeEnabled && Object.keys(config).length === 0)) {
    return null;
  }
  const office = { ...config, enabled: Boolean(form.officeEnabled) };
  const limits = { ...(config.limits || {}) };
  const maxAgents = wholeNumber(form.officeMaxAgents);
  const maxActiveWorkers = wholeNumber(form.officeMaxActiveWorkers);
  if (maxAgents !== null) {
    limits.max_agents = maxAgents;
  }
  if (maxActiveWorkers !== null) {
    limits.max_active_workers = maxActiveWorkers;
  }
  if (Object.keys(limits).length > 0) {
    office.limits = limits;
  }
  const roles = (form.officeRoles || []).map((role) => {
    const entry = { name: String(role.name || "").trim(), prompt: String(role.prompt || "") };
    const priority = wholeNumber(role.priority);
    entry.priority = priority === null ? OFFICE_ROLE_LOWEST_PRIORITY : priority;
    const agents = wholeNumber(role.agents);
    if (agents !== null) {
      entry.agents = agents;
    }
    if (Array.isArray(role.tools) && role.tools.length > 0) {
      entry.tools = role.tools;
    }
    return entry;
  });
  if (roles.length > 0) {
    office.roles = roles;
  } else {
    delete office.roles;
  }
  const agents = (form.officeAgents || []).map((agent) => {
    const role = String(agent.role || "").trim();
    return role ? { role, text: String(agent.text || "") } : { text: String(agent.text || "") };
  });
  if (agents.length > 0) {
    office.agents = agents;
  } else {
    delete office.agents;
  }
  return office;
}

export function validateOfficeForm(form) {
  const errors = [];
  if (form?.planeMode !== "llm" || !form?.officeEnabled) {
    return errors;
  }
  const maxAgents = wholeNumber(form.officeMaxAgents);
  const maxActiveWorkers = wholeNumber(form.officeMaxActiveWorkers);
  if (maxAgents === null || maxAgents < 1 || maxAgents > 32) {
    errors.push("Office max agents must be a whole number from 1 to 32.");
  }
  if (maxActiveWorkers === null || maxActiveWorkers < 1 || maxActiveWorkers > 16) {
    errors.push("Office active workers must be a whole number from 1 to 16.");
  } else if (maxAgents !== null && maxActiveWorkers > maxAgents) {
    errors.push("Office active workers must not exceed office max agents.");
  }
  const roles = form.officeRoles || [];
  if (roles.length > OFFICE_MAX_ROLES) {
    errors.push(`Office roles: at most ${OFFICE_MAX_ROLES} roles.`);
  }
  const names = new Set();
  let fixedAgents = 0;
  roles.forEach((role, index) => {
    const name = String(role.name || "").trim();
    const label = name || `#${index + 1}`;
    if (!ROLE_NAME.test(name)) {
      errors.push(`Office role ${label}: the name must use a-z, 0-9, "_" or "-" (at most 48).`);
    } else if (names.has(name)) {
      errors.push(`Office role ${label}: the name is used two times.`);
    } else if (name === "universal") {
      errors.push("Office role universal: the name is kept for the universal agents.");
    }
    names.add(name);
    const priority = wholeNumber(role.priority);
    if (priority === null || priority > OFFICE_ROLE_LOWEST_PRIORITY) {
      errors.push(`Office role ${label}: the priority must be a whole number from 0 to 100.`);
    }
    if (String(role.agents ?? "").trim()) {
      const agents = wholeNumber(role.agents);
      if (agents === null || agents < 1 || agents > OFFICE_MAX_ROLE_AGENTS) {
        errors.push(`Office role ${label}: the agents must be empty or a whole number from 1 to ${OFFICE_MAX_ROLE_AGENTS}.`);
      } else {
        fixedAgents += agents;
      }
    }
    if (!String(role.prompt || "").trim()) {
      errors.push(`Office role ${label}: the prompt is required.`);
    } else if (String(role.prompt).length > 8000) {
      errors.push(`Office role ${label}: the prompt must be at most 8000 characters.`);
    }
  });
  if (maxAgents !== null && fixedAgents > maxAgents) {
    errors.push("Office roles: the agents of the roles must not exceed office max agents.");
  }
  const agents = form.officeAgents || [];
  if (agents.length > OFFICE_MAX_AGENT_ENTRIES) {
    errors.push(`Office agents: at most ${OFFICE_MAX_AGENT_ENTRIES} agents.`);
  }
  const fixedOfRole = new Map(
    roles
      .filter((role) => wholeNumber(role.agents) !== null)
      .map((role) => [String(role.name || "").trim(), wholeNumber(role.agents)]),
  );
  const entriesOfRole = new Map();
  let universal = 0;
  agents.forEach((agent, index) => {
    const label = `#${index + 1}`;
    const text = String(agent.text || "");
    if (!text.trim()) {
      errors.push(`Office agent ${label}: the description is required.`);
    } else if (text.length > OFFICE_AGENT_TEXT_LIMIT) {
      errors.push(`Office agent ${label}: the description must be at most ${OFFICE_AGENT_TEXT_LIMIT} characters.`);
    }
    const role = String(agent.role || "").trim();
    if (!role) {
      universal += 1;
      return;
    }
    if (!fixedOfRole.has(role)) {
      errors.push(`Office agent ${label}: the role ${role} must have a fixed number of agents.`);
      return;
    }
    const count = (entriesOfRole.get(role) || 0) + 1;
    entriesOfRole.set(role, count);
    if (count === fixedOfRole.get(role) + 1) {
      errors.push(`Office agents: the role ${role} has more descriptions than agents.`);
    }
  });
  if (maxAgents !== null && universal > 0 && universal + fixedAgents > maxAgents) {
    errors.push("Office agents: the universal agents and the agents of the roles must not exceed office max agents.");
  }
  return errors;
}
