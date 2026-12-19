import { readFileSync } from "node:fs";
import { parseSync } from "vite";
import { describe, expect, it } from "vitest";
import { ANY, ApiRequests } from "./apiRequests.js";
import { ApiRoutes } from "./apiRoutes.js";

const repositoryFile = (path) =>
  readFileSync(new URL(`../../../../${path}`, import.meta.url), "utf8");
// The vault service of the controller sends only these parts to the vault. The
// other forwarding routes send each path to a program of the plane.
const vault = repositoryFile("api/src/knowledge/knowledge_vault_http_service.cpp");
const vaultParts = [...vault.matchAll(/suffix\.rfind\("\/([a-z-]+)", 0\) == 0/g)]
  .map(([, part]) => part);
const planeVaultParts = [...vault.match(/data_routes\{([^}]*)\}/)[1].matchAll(/"([a-z-]+)"/g)]
  .map(([, part]) => part);
const table = new ApiRoutes(JSON.parse(repositoryFile("operations/routes.json")), {
  "/api/v1/knowledge-vault/{path*}": vaultParts,
  "/api/v1/planes/{id}/knowledge-vault/{path*}": [...planeVaultParts, "status"],
});
const sources = import.meta.glob(["/src/**/*.{js,jsx}", "!/src/**/*.test.*", "!/src/contract/**"], {
  eager: true, query: "?raw", import: "default",
});
// The modules that build API paths. A hook module needs React and a browser.
const loaders = import.meta.glob(["/src/**/*.js", "!/src/**/*.test.js", "!/src/**/use[A-Z]*.js"]);
const modules = Object.fromEntries(await Promise.all(Object.entries(loaders)
  .filter(([file]) => sources[file]?.includes("/api/v1"))
  .map(async ([file, load]) => [file, await load()])));

function parse(file, text) {
  const { program, errors } = parseSync(file, text, { lang: "jsx", preserveParens: false });
  if (errors.length > 0) {
    throw new Error(`${file}: ${errors[0].message}`);
  }
  return program;
}

function requestsOf(text) {
  return new ApiRequests({ "/src/a.jsx": text }, modules, parse).list();
}

const requests = new ApiRequests(sources, modules, parse);
// The Hugging Face Hub is not the controller.
const listed = requests.list().filter(({ path }) => !path.startsWith("https://"));

// Actions that come from another file or from the state of a page: the path with
// an unknown action, the function that gets the action as an argument, and the
// actions that the function sends to another path.
const trainingControl = {
  name: "control", index: 1, file: "/src/TrainingWorkspace.jsx", other: ["delete"],
};
const ACTIONS = {
  [`/api/v1/planes/${ANY}/${ANY}`]: {
    name: "executePlaneAction", index: 0, other: ["delete"],
  },
  [`/api/v1/mcp/keys/${ANY}/${ANY}`]: {
    name: "askConfirmation", index: 0, file: "/src/McpSettings.jsx", other: ["save"],
  },
  [`/api/v1/training/runs/${ANY}/${ANY}`]: trainingControl,
  [`/api/v1/training/jobs/${ANY}/${ANY}`]: trainingControl,
};
const actionsOf = (source, { other, ...use }) =>
  source.valuesGivenTo(use).filter((action) => !other.includes(action));
// A method and a path that the source can join, but the UI never does.
const IMPOSSIBLE = {
  [`DELETE /api/v1/training/runs/${ANY}`]: "only a job has the delete button",
  "PATCH /api/v1/planes": "only the form of a stored plane makes a patch",
};
const known = listed.flatMap(({ path, ...request }) => Object.hasOwn(ACTIONS, path)
  ? actionsOf(requests, ACTIONS[path])
    .map((action) => ({ ...request, path: path.slice(0, -ANY.length) + action }))
  : [{ ...request, path }])
  .filter(({ methods, path }) => !Object.hasOwn(IMPOSSIBLE, `${methods} ${path}`));

describe("the routes that the UI calls", () => {
  it("reads the path of each request", () => {
    expect(listed.filter(({ path }) => !path.startsWith("/api/v1/"))).toEqual([]);
    expect(listed.length).toBeGreaterThan(150);
  });

  it("reads the method of each request", () => {
    expect(listed.filter(({ methods }) => methods.length === 0)).toEqual([]);
  });

  it("finds the callers that give an action", () => {
    for (const [path, action] of Object.entries(ACTIONS)) {
      expect(actionsOf(requests, action).length, path).toBeGreaterThan(1);
    }
  });

  it("reads each use of a request function", () => {
    expect(requests.unreadable()).toEqual([]);
  });

  it("finds each path and method in the route table", () => {
    expect(known.filter(({ methods, path }) => !table.has(methods, path))).toEqual([]);
  });

  it("shows an MCP address that the controller serves", () => {
    expect(sources["/src/McpSettings.jsx"]).toContain('publicPath("/mcp")');
    expect(table.has(["POST"], "/mcp")).toBe(true);
  });

  it("needs each exception", () => {
    const paths = new Set(listed.map(({ path }) => path));
    const requestsOfPage = new Set(listed.map(({ methods, path }) => `${methods} ${path}`));
    expect(Object.keys(ACTIONS).filter((path) => !paths.has(path))).toEqual([]);
    expect(Object.keys(IMPOSSIBLE).filter((request) => !requestsOfPage.has(request))).toEqual([]);
  });

  it("reaches each API path that the source names", () => {
    const unused = requests.literals()
      .filter(({ text }) => !listed.some(({ path }) => path.startsWith(text.split("?")[0])));
    expect(unused).toEqual([]);
  });
});

describe("the request reader", () => {
  it("follows path functions, parameters and properties", () => {
    expect(requestsOf(`
      import { planePath, trainingPath } from "./app/api.js";
      const root = "/api/v1/mcp";
      function Panel({ path, id }) {
        const send = (body) => ({ method: "POST", body });
        async function change(target, method) { await fetchJson(target, { method }); }
        change(\`\${root}/keys/\${id}\`, "DELETE");
        fetchJson(path(\`runs/\${id}/\${id ? "stop" : "resume"}\`), send({}));
        fetchJson(planePath(id, "skills"));
      }
      const page = <Panel path={trainingPath} />;
    `)).toEqual([
      { file: "/src/a.jsx", methods: ["DELETE"], path: `/api/v1/mcp/keys/${ANY}` },
      { file: "/src/a.jsx", methods: ["POST"], path: `/api/v1/training/runs/${ANY}/stop` },
      { file: "/src/a.jsx", methods: ["POST"], path: `/api/v1/training/runs/${ANY}/resume` },
      { file: "/src/a.jsx", methods: ["GET"], path: `/api/v1/planes/${ANY}/skills` },
    ]);
  });

  it("does not take the calls of one file for all calls of a function that goes on", () => {
    const text = (use, start = "") =>
      `${start} function run(action) { fetchJson("/api/v1/planes/" + action); }
      run("stop"); ${use}`;
    const paths = (use) => [...new Set(requestsOf(text(use)).map(({ path }) => path))];
    expect(paths("")).toEqual(["/api/v1/planes/stop"]);
    for (const use of ["useCallback(f, [run]);", "x.run; x = { run: 1 };"]) {
      expect(paths(use), use).toEqual(["/api/v1/planes/stop"]);
    }
    for (const use of ["x = { run };", "x = { act: run };", "<A onAct={run} />;",
      "<A onAct={ready ? run : null} />;", "x = [run];", "register([run]);",
      "useEffect(run);", "export { run };"]) {
      expect(paths(use), use).toEqual(["/api/v1/planes/stop", `/api/v1/planes/${ANY}`]);
    }
    expect(requestsOf(text("", "export")).map(({ path }) => path))
      .toContain(`/api/v1/planes/${ANY}`);
  });

  it("keeps the method of a call with its path", () => {
    const found = requestsOf(`
      const base = "/api/v1/training/drafts";
      async function change(path, method) { await fetchJson(path, { method }); }
      change(base, "POST");
      change(\`\${base}/1\`, "PUT");
      function save(edit) {
        const path = edit ? "/api/v1/planes/a" : "/api/v1/planes";
        fetchJson(path, { method: edit ? "PUT" : "POST" });
      }
    `).map(({ methods, path }) => `${methods} ${path}`);
    expect(found).toEqual([
      "POST /api/v1/training/drafts", "PUT /api/v1/training/drafts/1",
      "PUT /api/v1/planes/a", "POST /api/v1/planes",
    ]);
  });

  it("reads each form of a request", () => {
    const found = requestsOf(`
      window.fetch("/api/v1/one");
      function Page(props) { props.fetchJson("/api/v1/two", { method: "PUT" }); }
      let path = "/api/v1/three";
      path = "/api/v1/four";
      path += "/five";
      fetchJson(path);
    `).map(({ methods, path }) => `${methods} ${path}`);
    expect(found).toEqual(expect.arrayContaining([
      "GET /api/v1/one", "PUT /api/v1/two", "GET /api/v1/three", "GET /api/v1/four",
      "GET /api/v1/four/five",
    ]));
  });

  it("finds a request that it cannot read", () => {
    const fault = (text) => new ApiRequests({ "/src/a.jsx": text }, modules, parse).unreadable();
    for (const text of ["const send = fetchJson;", "const send = window.fetch;",
      "run(fetchJson);", "const { fetchJson: send } = props;", "<A load={fetchJson} />;",
      "new XMLHttpRequest();", "navigator.sendBeacon('/api/v1/one');",
      "fetchJson.call(null, '/api/v1/one');"]) {
      expect(fault(text), text).toHaveLength(1);
    }
    expect(fault("function A({ fetchJson }) { return <B fetchJson={fetchJson} />; }")).toEqual([]);
  });

  it("reads the actions that the callers give", () => {
    const given = (text, file) => new ApiRequests({ "/src/a.jsx": text }, modules, parse)
      .valuesGivenTo({ name: "act", index: 1, file });
    for (const [text, actions] of [
      ['function act(item, action) {} act(pick(item), "pause");', ["pause"]],
      ['props.act(item, state === "running" ? "stop" : "start");', ["stop", "start"]],
      ["const { act } = props; <A act={act} />;", []],
      ["act(item, pick(item));", [ANY]],
      ["<A onAction={act} />;", [ANY]],
      ["const send = act;", [ANY]],
      ['const act = async (item, action) => {}; act(item, "pause");', ["pause"]],
      ['a.b("stop"); <A onAction={(action) => act(1, action)} />;', [ANY]],
    ]) {
      expect(given(text), text).toEqual(actions);
    }
    expect(given("<A act={act} />;", "/src/a.jsx")).toEqual([ANY]);
  });

  it("does not take an unknown value for an action of a route", () => {
    expect(table.has(["POST"], `/api/v1/planes/${ANY}/${ANY}`)).toBe(false);
    expect(table.has(["GET"], `/api/v1/planes/${ANY}`)).toBe(true);
    expect(table.has(["GET", "POST"], `/api/v1/planes/${ANY}`)).toBe(false);
  });

  it("knows the paths that the controller sends to a vault", () => {
    expect(vaultParts.length).toBeGreaterThan(10);
    expect(planeVaultParts.length).toBeGreaterThan(10);
    expect(planeVaultParts.filter((part) => !vaultParts.includes(part))).toEqual([]);
    for (const root of ["/api/v1", `/api/v1/planes/${ANY}`]) {
      expect(table.has(["GET"], `${root}/knowledge-vault/blocks/b1`)).toBe(true);
      expect(table.has(["GET"], `${root}/knowledge-vault/jobs`)).toBe(false);
    }
  });

  it("refuses an unknown path and a wrong method", () => {
    const [unknown, method, right] = requestsOf(`
      fetchJson("/api/v1/planes-old");
      fetchJson("/api/v1/planes", { method: "DELETE" });
      fetchJson("/api/v1/planes?limit=1");
    `);
    expect(table.has(unknown.methods, unknown.path)).toBe(false);
    expect(table.has(method.methods, method.path)).toBe(false);
    expect(table.has(right.methods, right.path)).toBe(true);
  });
});
