import { parseLineSeparatedValues } from "./app/format.js";

export const NO_GROUP_TREE_PATH = "__no_group__";

function normalizeGroupPath(value) {
  if (String(value || "") === NO_GROUP_TREE_PATH) {
    return NO_GROUP_TREE_PATH;
  }
  return String(value || "")
    .split(/[\\/]/)
    .map((item) => item.trim())
    .filter(Boolean)
    .join("/");
}

function splitGroupPath(value) {
  const normalized = normalizeGroupPath(value);
  return normalized && normalized !== NO_GROUP_TREE_PATH ? normalized.split("/") : [];
}

export function formatSkillGroupPath(groupPath) {
  const normalized = normalizeGroupPath(groupPath);
  return normalized && normalized !== NO_GROUP_TREE_PATH ? normalized : "No group";
}

function buildSkillSearchHaystack(item) {
  return [
    item?.id,
    item?.name,
    normalizeGroupPath(item?.group_path),
    item?.kind,
    item?.usage_summary,
    item?.review_status,
    item?.blocked_reason,
    item?.internal ? "internal support layer" : "user facing",
    ...skillPlaneNames(item),
  ]
    .join(" ")
    .toLowerCase();
}

export function skillPlaneNames(item) {
  return Array.isArray(item?.plane_names) ? item.plane_names : [];
}

function matchesSelectedGroup(item, selectedGroupPath) {
  const normalizedGroup = normalizeGroupPath(selectedGroupPath);
  if (!normalizedGroup) {
    return true;
  }
  const itemGroup = normalizeGroupPath(item?.group_path);
  if (normalizedGroup === NO_GROUP_TREE_PATH) {
    return !itemGroup;
  }
  return itemGroup === normalizedGroup || itemGroup.startsWith(`${normalizedGroup}/`);
}

function sortGroupTree(node) {
  node.children.sort((left, right) => left.label.localeCompare(right.label));
  node.children.forEach(sortGroupTree);
  return node;
}

function ensureGroupNode(root, pathMap, groupPath) {
  const segments = splitGroupPath(groupPath);
  let currentNode = root;
  let currentPath = "";
  for (const segment of segments) {
    currentPath = currentPath ? `${currentPath}/${segment}` : segment;
    let child = pathMap.get(currentPath);
    if (!child) {
      child = {
        path: currentPath,
        label: segment,
        depth: splitGroupPath(currentPath).length,
        direct_skill_count: 0,
        total_skill_count: 0,
        children: [],
      };
      pathMap.set(currentPath, child);
      currentNode.children.push(child);
    }
    currentNode = child;
  }
  return currentNode;
}

export function buildSkillsFactoryGroupTree(items, explicitGroups = []) {
  const root = {
    path: "",
    label: "All skills",
    depth: 0,
    direct_skill_count: 0,
    total_skill_count: 0,
    children: [],
  };
  const pathMap = new Map([["", root]]);
  const nextItems = Array.isArray(items) ? items : [];
  const nextGroups = Array.isArray(explicitGroups) ? explicitGroups : [];

  for (const group of nextGroups) {
    const groupPath =
      typeof group === "string" ? normalizeGroupPath(group) : normalizeGroupPath(group?.path);
    if (!groupPath || groupPath === NO_GROUP_TREE_PATH) {
      continue;
    }
    ensureGroupNode(root, pathMap, groupPath);
  }

  let noGroupNode = null;
  for (const item of nextItems) {
    const segments = splitGroupPath(item?.group_path);
    root.total_skill_count += 1;
    if (segments.length === 0) {
      if (!noGroupNode) {
        noGroupNode = {
          path: NO_GROUP_TREE_PATH,
          label: "No group",
          depth: 1,
          direct_skill_count: 0,
          total_skill_count: 0,
          children: [],
        };
        root.children.push(noGroupNode);
      }
      noGroupNode.direct_skill_count += 1;
      noGroupNode.total_skill_count += 1;
      continue;
    }
    let currentNode = root;
    let currentPath = "";
    for (const segment of segments) {
      currentPath = currentPath ? `${currentPath}/${segment}` : segment;
      const child = pathMap.get(currentPath) || ensureGroupNode(root, pathMap, currentPath);
      child.total_skill_count += 1;
      currentNode = child;
    }
    currentNode.direct_skill_count += 1;
  }

  return sortGroupTree(root);
}

export function collectSkillsFactoryTreePaths(node) {
  if (!node || typeof node !== "object") {
    return [];
  }
  return [
    node.path || "",
    ...(Array.isArray(node.children)
      ? node.children.flatMap((child) => collectSkillsFactoryTreePaths(child))
      : []),
  ];
}

export function collectGroupSkillIds(items, selectedGroupPath) {
  return (Array.isArray(items) ? items : [])
    .filter((item) => matchesSelectedGroup(item, selectedGroupPath))
    .map((item) => item.id)
    .filter(Boolean);
}

export function isBuiltinSkillsFactoryGroupPath(path) {
  return normalizeGroupPath(path) === NO_GROUP_TREE_PATH;
}

export function sortSkillsFactoryItems(items, sortKey) {
  const nextItems = [...(Array.isArray(items) ? items : [])];
  nextItems.sort((left, right) => {
    if (sortKey === "plane_count") {
      const diff = skillPlaneNames(right).length - skillPlaneNames(left).length;
      if (diff !== 0) {
        return diff;
      }
    }
    const groupDiff = normalizeGroupPath(left?.group_path).localeCompare(
      normalizeGroupPath(right?.group_path),
    );
    if (groupDiff !== 0) {
      return groupDiff;
    }
    return String(left?.name || "").localeCompare(String(right?.name || ""));
  });
  return nextItems;
}

export function filterSkillsFactoryItems(items, search, selectedGroupPath = "") {
  const needle = String(search || "").trim().toLowerCase();
  return (Array.isArray(items) ? items : []).filter((item) => {
    if (!matchesSelectedGroup(item, selectedGroupPath)) {
      return false;
    }
    if (!needle) {
      return true;
    }
    return buildSkillSearchHaystack(item).includes(needle);
  });
}

export function filterPlaneSelectableSkills(items, search, selectedGroupPath = "") {
  return filterSkillsFactoryItems(items, search, selectedGroupPath);
}

// Skill ids of new skills. Migrated skills can keep other ids.
export const SKILL_ID_PATTERN = /^[a-z][a-z0-9-]{0,63}$/;
export const INSTRUCTIONS_USAGE_MAX_BYTES = 64 * 1024;

const REVIEW_STATUS_CLASSES = {
  approved: "is-healthy",
  draft: "",
  rejected: "is-critical",
  revoked: "is-warning",
};

export function reviewStatusClass(status) {
  return REVIEW_STATUS_CLASSES[status] ?? "";
}

export function formatSkillVersion(version) {
  const number = Number(version || 0);
  return number > 0 ? `v${number}` : "no approved version";
}

// The state of a skill in the catalog: blocked, without an approved version, or available.
export function skillAvailability(item) {
  if (item?.blocked_reason) {
    return { state: "blocked", label: "blocked", className: "is-critical" };
  }
  if (!(Number(item?.current_version || 0) > 0)) {
    return { state: "unavailable", label: "no approved version", className: "is-warning" };
  }
  return { state: "available", label: formatSkillVersion(item.current_version), className: "is-healthy" };
}

function arrayOf(value) {
  return Array.isArray(value) ? value : [];
}

function objectOf(value) {
  return value && typeof value === "object" && !Array.isArray(value) ? value : {};
}

// One shape for the version summary and the full version JSON of the controller.
export function normalizeSkillVersion(raw) {
  const value = objectOf(raw);
  const review = objectOf(value.review);
  const packageValue = objectOf(value.package);
  const tests = objectOf(value.tests);
  return {
    skillId: value.skillId || "",
    version: Number(value.version || 0),
    kind: value.kind || "",
    usage: value.usage || "",
    matchTerms: arrayOf(value.matchTerms),
    extends: value.extends?.skillId ? value.extends : null,
    entrypoint: value.entrypoint || "",
    runtime: objectOf(value.runtime),
    inputSchema: objectOf(value.inputSchema),
    outputSchema: objectOf(value.outputSchema),
    effects: arrayOf(value.effects),
    limits: objectOf(value.limits),
    packageFiles: arrayOf(packageValue.files),
    packageSha256: packageValue.sha256 || "",
    tests: Object.keys(tests).length > 0 ? tests : null,
    author: objectOf(value.author),
    status: review.status || "",
    checks: arrayOf(review.checks),
    reason: review.reason || "",
    problems: arrayOf(review.problems),
    createdAt: value.createdAt || "",
    reviewedAt: value.reviewedAt || "",
  };
}

// The skill detail: the skill record, its versions (newest first) and the planes that use it.
export function parseSkillDetail(payload) {
  const value = objectOf(payload);
  const skill = value.skill && typeof value.skill === "object" ? value.skill : value;
  const planeNames = arrayOf(value.planes)
    .map((item) => (typeof item === "string" ? item : item?.plane_name || item?.name))
    .filter(Boolean);
  return {
    skill,
    versions: arrayOf(value.versions)
      .map(normalizeSkillVersion)
      .sort((left, right) => right.version - left.version),
    planeNames: planeNames.length > 0 ? planeNames : skillPlaneNames(skill),
  };
}

// The first version sets the kind of a skill; later versions keep it.
export function skillKind(detail) {
  return detail?.versions?.[0]?.kind || detail?.skill?.kind || "";
}

// An operator can add an instructions version to a skill without versions or to an instructions skill.
export function acceptsInstructionsVersion(detail) {
  return (detail?.versions?.length || 0) === 0 || skillKind(detail) === "instructions";
}

// The reviewed version in an approve reply: the version JSON, or an object with a `version` field.
export function reviewedSkillVersion(payload) {
  const value = objectOf(payload);
  if (value.review) {
    return normalizeSkillVersion(value);
  }
  const nested = objectOf(value.version);
  return nested.review ? normalizeSkillVersion(nested) : null;
}

export function summarizeSkillTests(tests) {
  if (!tests) {
    return null;
  }
  const total = Number(tests.total || 0);
  const failed = Number(tests.failed || 0);
  const skipped = Number(tests.skipped || 0);
  return {
    passed: tests.passed === true,
    total,
    failed,
    skipped,
    succeeded: Math.max(total - failed - skipped, 0),
    report: String(tests.report || ""),
    error: String(tests.error || ""),
    violation: String(tests.violation || ""),
    runAt: tests.runAt || "",
  };
}

export function formatSkillJson(value) {
  return JSON.stringify(value ?? {}, null, 2);
}

// Package file contents come as base64. A file that is not UTF-8 text is shown as binary.
export function decodeSkillPackageFile(contentBase64) {
  try {
    const binary = atob(String(contentBase64 || ""));
    const bytes = Uint8Array.from(binary, (char) => char.charCodeAt(0));
    return { text: new TextDecoder("utf-8", { fatal: true }).decode(bytes), binary: false };
  } catch {
    return { text: "", binary: true };
  }
}

export function buildEmptyFactorySkillForm(groupPath = "") {
  return { id: "", name: "", groupPath, internal: false };
}

export function buildFactorySkillMetadataForm(skill) {
  return {
    name: skill?.name || "",
    groupPath: skill?.group_path || "",
    internal: skill?.internal === true,
  };
}

export function buildEmptyInstructionsVersionForm() {
  return { usage: "", matchTermsText: "" };
}

export function buildCreateFactorySkillPayload(form) {
  const id = String(form?.id || "").trim();
  const name = String(form?.name || "").trim();
  if (!name) {
    return { error: "Name is required." };
  }
  if (id && !SKILL_ID_PATTERN.test(id)) {
    return {
      error: "Id must start with a lowercase letter and contain only lowercase letters, digits and \"-\" (64 characters maximum).",
    };
  }
  return {
    payload: {
      ...(id ? { id } : {}),
      name,
      group_path: String(form?.groupPath || "").trim(),
      internal: Boolean(form?.internal),
    },
  };
}

export function buildFactorySkillMetadataPayload(form) {
  const name = String(form?.name || "").trim();
  if (!name) {
    return { error: "Name is required." };
  }
  return {
    payload: {
      name,
      group_path: String(form?.groupPath || "").trim(),
      internal: Boolean(form?.internal),
    },
  };
}

export function buildInstructionsVersionPayload(form) {
  const usage = String(form?.usage || "").trim();
  if (!usage) {
    return { error: "Usage is required." };
  }
  if (new TextEncoder().encode(usage).length > INSTRUCTIONS_USAGE_MAX_BYTES) {
    return { error: "Usage must not be larger than 64 KB." };
  }
  const matchTerms = [...new Set(parseLineSeparatedValues(form?.matchTermsText))];
  return {
    payload: {
      kind: "instructions",
      usage,
      matchTerms,
      author: { createdIn: "operator" },
    },
  };
}
