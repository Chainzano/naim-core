// Writes dist/naim-routes.json: the routes that this Web UI calls. The release of
// the controller reads it from the running Web UI (scripts/ci/check-web-ui-routes.py).
import { writeFile } from "node:fs/promises";
import { createServer } from "vite";

// The controller does not know the base path of the Web UI, so the list has no base path.
const server = await createServer({
  base: "/", appType: "custom", logLevel: "error", optimizeDeps: { noDiscovery: true },
  server: { middlewareMode: true, hmr: false, watch: null, ws: false },
});
try {
  const { known } = await server.ssrLoadModule("/src/contract/uiRequests.js");
  const { ANY } = await server.ssrLoadModule("/src/contract/apiRequests.js");
  // "{}" is a value that the source does not tell, for example an id.
  const routes = [...new Set(known.flatMap(({ methods, path }) => methods.map(
    (method) => `${method} ${path.split("?")[0].replaceAll(ANY, "{}")}`)))].sort();
  // The contract test has the same limit.
  if (routes.length < 100) {
    throw new Error(`the source has only ${routes.length} routes`);
  }
  const wrong = routes.find((route) => !route.split(" ")[1].startsWith("/api/v1/"));
  if (wrong) {
    throw new Error(`${wrong} is not a route of the controller`);
  }
  const text = JSON.stringify({ contract_version: 1, routes }, null, 1);
  await writeFile(new URL("../dist/naim-routes.json", import.meta.url), `${text}\n`);
  console.log(`dist/naim-routes.json has ${routes.length} routes`);
} finally {
  await server.close();
}
