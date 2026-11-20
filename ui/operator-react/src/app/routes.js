// URL paths of the operator pages. The router basename holds the public base path.
export const PAGE_PATHS = {
  overview: "/",
  planes: "/planes",
  models: "/models",
  training: "/training",
  nodes: "/nodes",
  knowledge: "/knowledge",
  skills: "/skills",
  access: "/access",
  settings: "/settings",
};

export const SETTINGS_SECTIONS = [
  ["general", "General"],
  ["training", "Training"],
];

export const MODELS_TABS = ["library", "quantization", "downloads"];

export function pagePath(page) {
  return PAGE_PATHS[page] || "/";
}

export function pageKeyFromPath(pathname) {
  const segment = String(pathname || "/").split("/")[1] || "";
  return Object.keys(PAGE_PATHS).find((key) => key !== "overview" && segment === key) || "overview";
}

// Returns the plane name of /planes/<name> and /planes/<name>/edit routes.
export function planeNameFromPath(pathname) {
  const match = /^\/planes\/([^/]+)/.exec(String(pathname || ""));
  if (!match || match[1] === "new") {
    return "";
  }
  return decodeURIComponent(match[1]);
}

export function planePagePath(planeName, suffix = "") {
  return `/planes/${encodeURIComponent(planeName)}${suffix ? `/${suffix}` : ""}`;
}

export function planeEditorPath(mode, planeName = "", step = "") {
  const base = mode === "new" ? "/planes/new" : planePagePath(planeName, "edit");
  return step ? `${base}?step=${encodeURIComponent(step)}` : base;
}

export function settingsSectionFromPath(pathname) {
  const segment = String(pathname || "").split("/")[2] || "";
  return SETTINGS_SECTIONS.some(([id]) => id === segment) ? segment : "general";
}

export function nodeNameFromPath(pathname) {
  const match = /^\/nodes\/([^/]+)/.exec(String(pathname || ""));
  if (!match || match[1] === "diagnostics") {
    return "";
  }
  return decodeURIComponent(match[1]);
}

export function trainingRunPath(runId) {
  return `/training?run=${encodeURIComponent(runId)}`;
}
