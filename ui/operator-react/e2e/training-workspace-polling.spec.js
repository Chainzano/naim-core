import { expect, test } from "@playwright/test";
import { readFile } from "node:fs/promises";

test("opening the editor stops hidden history and job streams, and History refreshes on return", async ({ page }) => {
  const calls = new Map();
  const job = { id: "saved-job", output_name: "Completed source", status: "completed", method: "dataset_prepare", node_name: "store01" };
  await page.clock.install();
  await page.route("**/api/v1/**", async route => {
    const path = new URL(route.request().url()).pathname;
    calls.set(path, (calls.get(path) || 0) + 1);
    const json = value => route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify(value) });
    if (path.endsWith("/stream")) return route.fulfill({ status: 200, contentType: "text/event-stream", body: "" });
    if (path.endsWith("/auth/state")) return json({ authenticated: true, setup_required: false, user: { username: "operator", role: "admin" } });
    if (path.endsWith("/training/runs")) return json({ runs: [{ ...job, kind: "job" }] });
    if (path.endsWith("/training/jobs")) return json({ jobs: [{id:"active-job",status:"running",method:"dataset_prepare"}] });
    if (path.endsWith("/training/jobs/saved-job")) return json({ job });
    if (/\/saved-job\/(metrics|logs|events)$/.test(path)) return json({ events: [] });
    if (path.endsWith("/training/blocks")) {
      const source = await readFile(new URL("../../../controller/src/training/training_workflow_catalog.inc", import.meta.url), "utf8");
      return json(JSON.parse(source.slice(source.indexOf("(") + 1, source.lastIndexOf(")CATALOG"))));
    }
    return json({ items: [], nodes: [], jobs: [], observations: [], events: [], plans: [], drafts: [], artifacts: [], datasets: [], models: [] });
  });
  await page.goto("/?page=models&tab=training");
  await page.locator(".training-run-list").getByRole("button").click();
  await expect(page.getByRole("region", { name: "Run activity", exact: true })).toBeVisible();
  await page.getByRole("button", { name: "New run", exact: true }).click();
  await expect(page.getByRole("button", { name: "Create empty workflow", exact: true })).toBeVisible();
  const watched = [...calls.keys()].filter(path => path.endsWith("/training/runs") || path.endsWith("/training/jobs") || path.includes("/training/jobs/saved-job"));
  const before = Object.fromEntries(watched.map(path => [path, calls.get(path)]));
  await page.clock.fastForward(15000);
  expect(Object.fromEntries(watched.map(path => [path, calls.get(path)]))).toEqual(before);
  await page.getByRole("button", { name: "History", exact: true }).click();
  await expect.poll(() => calls.get("/api/v1/training/runs")).toBeGreaterThan(before["/api/v1/training/runs"]);
  await expect.poll(() => calls.get("/api/v1/training/jobs/saved-job")).toBeGreaterThan(before["/api/v1/training/jobs/saved-job"]);
});


test("an open graph uses one snapshot and does not load editor resources", async ({page}) => {
  let releaseHistory;
  const heldHistory = new Promise(resolve => { releaseHistory = resolve; });
  let details = 0, snapshots = 0, editorRequests = 0;
  const run = {id:"selected-graph",output_name:"Selected graph",kind:"run",status:"queued",stages:[],budget:{limit_hours:0},graph:{nodes:[],edges:[]},completed_stages:0,total_stages:0};
  await page.clock.install();
  await page.route("**/api/v1/**", async route => {
    const url = new URL(route.request().url()), path = url.pathname;
    const json = value => route.fulfill({status:200,contentType:"application/json",body:JSON.stringify(value)});
    if (path.endsWith("/stream")) return route.fulfill({status:200,contentType:"text/event-stream",body:""});
    if (path.endsWith("/auth/state")) return json({authenticated:true,setup_required:false,user:{username:"operator",role:"admin"}});
    if (path.endsWith("/training/runs")) { expect(url.searchParams.get("view")).toBe("summary");await heldHistory;return json({runs:[run]}); }
    if (path.endsWith("/training/runs/selected-graph")) { details++;return json({run}); }
    if (path.endsWith("/selected-graph/snapshot")) { snapshots++;return json({run}); }
    if (/\/training\/(resources|drafts)$/.test(path)) { editorRequests++; return json({}); }
    if (path.endsWith("/training/blocks")) {
      const source=await readFile(new URL("../../../controller/src/training/training_workflow_catalog.inc",import.meta.url),"utf8");
      return json(JSON.parse(source.slice(source.indexOf("(")+1,source.lastIndexOf(")CATALOG"))));
    }
    return json({items:[],nodes:[],jobs:[],observations:[],events:[],plans:[],drafts:[],artifacts:[],datasets:[],models:[]});
  });
  await page.goto("/?page=models&tab=training&run=selected-graph");
  await expect(page.getByRole("button",{name:"Steps",exact:true})).toBeVisible();
  expect(snapshots).toBe(1);
  expect(details).toBe(0);
  expect(editorRequests).toBe(0);
  await page.clock.fastForward(15000);
  expect(details).toBe(0);
  expect(editorRequests).toBe(0);
  await expect.poll(() => snapshots).toBeGreaterThan(1);
  releaseHistory();
});


test("slow background job summaries cannot overlap", async ({page}) => {
  let calls=0, releaseJobs;
  const heldJobs = new Promise(resolve => { releaseJobs=resolve; });
  await page.clock.install();
  await page.route("**/api/v1/**", async route => {
    const url=new URL(route.request().url()),path=url.pathname;
    const json=value=>route.fulfill({status:200,contentType:"application/json",body:JSON.stringify(value)});
    if(path.endsWith("/stream")) return route.fulfill({status:200,contentType:"text/event-stream",body:""});
    if(path.endsWith("/auth/state")) return json({authenticated:true,setup_required:false,user:{username:"operator",role:"admin"}});
    if(path.endsWith("/training/jobs")) {
      expect(url.searchParams.get("view")).toBe("summary");
      calls++;if(calls===2) await heldJobs;
      return json({jobs:[{id:"active-job",status:"running",method:"dataset_prepare"}]});
    }
    return json({runs:[],items:[],nodes:[],jobs:[],observations:[],events:[],plans:[],drafts:[],artifacts:[],datasets:[],models:[]});
  });
  await page.goto("/?page=models&tab=training");
  await expect(page.getByRole("heading",{name:"Training runs",exact:true})).toBeVisible();
  await page.clock.fastForward(5000);
  await expect.poll(()=>calls).toBe(2);
  await page.clock.fastForward(5000);
  await page.clock.fastForward(5000);
  expect(calls).toBe(2);
  releaseJobs();
});
