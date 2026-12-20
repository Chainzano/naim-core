import { parseSync } from "vite";
import { ANY, ApiRequests } from "./apiRequests.js";

// The requests of this Web UI. The route contract test and the list of routes in
// the image (scripts/write-routes.mjs) use them. Only Vite can load this file.

export const sources = import.meta.glob(["/src/**/*.{js,jsx}", "!/src/**/*.test.*", "!/src/contract/**"], {
  eager: true, query: "?raw", import: "default",
});
// The modules that build API paths. A hook module needs React and a browser.
const loaders = import.meta.glob(["/src/**/*.js", "!/src/**/*.test.js", "!/src/**/use[A-Z]*.js"]);
export const modules = Object.fromEntries(await Promise.all(Object.entries(loaders)
  .filter(([file]) => sources[file]?.includes("/api/v1"))
  .map(async ([file, load]) => [file, await load()])));

export function parse(file, text) {
  const { program, errors } = parseSync(file, text, { lang: "jsx", preserveParens: false });
  if (errors.length > 0) {
    throw new Error(`${file}: ${errors[0].message}`);
  }
  return program;
}

export const requests = new ApiRequests(sources, modules, parse);
// The Hugging Face Hub is not the controller.
export const listed = requests.list().filter(({ path }) => !path.startsWith("https://"));

// Actions that come from another file or from the state of a page: the path with
// an unknown action, the function that gets the action as an argument, and the
// actions that the function sends to another path.
const trainingControl = {
  name: "control", index: 1, file: "/src/TrainingWorkspace.jsx", other: ["delete"],
};
export const ACTIONS = {
  [`/api/v1/planes/${ANY}/${ANY}`]: {
    name: "executePlaneAction", index: 0, other: ["delete"],
  },
  [`/api/v1/mcp/keys/${ANY}/${ANY}`]: {
    name: "askConfirmation", index: 0, file: "/src/McpSettings.jsx", other: ["save"],
  },
  [`/api/v1/training/runs/${ANY}/${ANY}`]: trainingControl,
  [`/api/v1/training/jobs/${ANY}/${ANY}`]: trainingControl,
};
export const actionsOf = (source, { other, ...use }) =>
  source.valuesGivenTo(use).filter((action) => !other.includes(action));
// A method and a path that the source can join, but the UI never does.
export const IMPOSSIBLE = {
  [`DELETE /api/v1/training/runs/${ANY}`]: "only a job has the delete button",
  "PATCH /api/v1/planes": "only the form of a stored plane makes a patch",
};
// Each item: file, methods and path.
export const known = listed.flatMap(({ path, ...request }) => Object.hasOwn(ACTIONS, path)
  ? actionsOf(requests, ACTIONS[path])
    .map((action) => ({ ...request, path: path.slice(0, -ANY.length) + action }))
  : [{ ...request, path }])
  .filter(({ methods, path }) => !Object.hasOwn(IMPOSSIBLE, `${methods} ${path}`));
