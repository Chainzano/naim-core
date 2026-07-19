import { readdir, stat } from "node:fs/promises";
import { join } from "node:path";

const assetsRoot = new URL("../dist/assets/", import.meta.url);
const entryBudgetBytes = 500 * 1024;
const lazyChunkBudgetBytes = 520 * 1024;
const files = (await readdir(assetsRoot)).filter((name) => name.endsWith(".js"));

for (const name of files) {
  const size = (await stat(join(assetsRoot.pathname, name))).size;
  const budget = name.startsWith("index-") ? entryBudgetBytes : lazyChunkBudgetBytes;
  if (size > budget) {
    throw new Error(`${name} is ${size} bytes; bundle budget is ${budget} bytes`);
  }
}

console.log("operator UI bundle budgets passed");
