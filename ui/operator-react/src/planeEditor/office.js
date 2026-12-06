// The agent office of a plane in the plane editor. The form edits the switch,
// the two agent limits and the roles. It keeps the other office fields
// (image, orchestrator, other limits, tools, policies, rooms) as they are, so
// a save does not remove them.

import { LOWEST_ROLE_PRIORITY as OFFICE_ROLE_LOWEST_PRIORITY } from "../office.js";

export const OFFICE_DEFAULT_MAX_AGENTS = 8;
export const OFFICE_DEFAULT_MAX_ACTIVE_WORKERS = 4;
export const OFFICE_MAX_ROLES = 16;
export const OFFICE_MAX_ROLE_AGENTS = 16;

const ROLE_NAME = /^[a-z0-9][a-z0-9_-]{0,47}$/;

export function newOfficeRole() {
  return { name: "", priority: String(OFFICE_ROLE_LOWEST_PRIORITY), agents: "", prompt: "", tools: [] };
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
  return errors;
}
