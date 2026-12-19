import { createHash } from "node:crypto";
import { test, expect } from "@playwright/test";
import axe from "axe-core";
import { mkdir } from "node:fs/promises";
import { join } from "node:path";
import { naimContracts } from "../naimContracts.js";
const { catalogue } = naimContracts.training;
const gallery = process.env.NAIM_TRAINING_GALLERY;

test("remote check selects its own node and GPU without a local worker registration", async ({page}, testInfo) => {
  const remote = {fingerprint:"a".repeat(64), name:"GX checks", nodes:[{node_name:"gx-private", session_state:"connected", gpu_telemetry:{devices:[{gpu_device:"0",name:"Target CUDA",total_vram_mb:0,free_vram_mb:0},{gpu_device:"1",name:"Discrete CUDA",total_vram_mb:24000,free_vram_mb:0}]}}]};
  const operation = {type:"runtime.remote-fixture.evaluate",label:"Check reader on target",description:"Copy checked input files before CUDA evaluation.",controller_check:remote,
    inputs:[],output:"report",fields:[
      {key:"node_name",type:"node",label:"Target node · GX checks",default:"",help:"Use this controller's target worker."},
      {key:"gpu_ids",type:"gpus",label:"GPUs",default:[],help:"GPU use belongs to the source experiment."}]};
  const state = await fixture(page,"training_operator",[operation]);
  state.drafts.push({id:"remote-check",revision:1,output_name:"Remote check · interface fixture",gpu_budget_hours:.1,
    graph:{nodes:[{id:"target",type:operation.type,position:{x:0,y:0},settings:{node_name:"",gpu_ids:[]}}],edges:[]}});
  await page.goto("/training");
  await page.getByRole("button",{name:"New run",exact:true}).click();
  await page.getByLabel("Open a saved draft",{exact:true}).selectOption("remote-check");
  const node = page.getByRole("combobox",{name:"Target node · GX checks",exact:true});
  await node.selectOption("gx-private");
  const shared = page.getByRole("checkbox",{name:/GPU 0 · Target CUDA/});
  await expect(shared.locator("..")).toContainText("Free GPU memory not reported");
  await expect(page.getByRole("checkbox",{name:/GPU 1 · Discrete CUDA/}).locator("..")).toContainText("0 MiB free");
  await shared.check();
  await page.getByRole("button",{name:"Save draft",exact:true}).click();
  await expect.poll(()=>state.drafts[0].graph.nodes[0].settings.gpu_ids).toEqual(["0"]);
  await expect(node.locator("option")).toHaveText(["Select a CUDA node","GX checks · gx-private"]);
  await expect(page.getByLabel("Maximum duration",{exact:true})).toHaveCount(0);
  expect(state.errors).toEqual([]);
  await screenshot(page,testInfo,"remote-check-target-selection");
});

test("administrator can refresh approved controller check methods", async ({page},testInfo) => {
  const state = await fixture(page);
  const fingerprint = "b".repeat(64); let refreshed=0;
  await page.route("**/api/v1/training/controller-links",route=>route.fulfill({contentType:"application/json",body:JSON.stringify({peers:[{identity:{fingerprint},name:"Trusted GX",endpoint:"https://gx.example",active:true,policy:{nodes:["gx-private"],runtimes:[{}]}}]})}));
  await page.route(`**/api/v1/training/controller-links/${fingerprint}/check`,route=>{refreshed++;return route.fulfill({contentType:"application/json",body:JSON.stringify({connection:{nodes:[{}],runtimes:[{}]}})});});
  await page.goto("/training");
  await page.getByRole("button",{name:"New run",exact:true}).click();
  await page.getByRole("link", { name: "Training settings", exact: true }).click();
  await page.getByText("Checks on another controller",{exact:true}).click();
  await page.getByRole("button",{name:"Refresh check methods",exact:true}).click();
  await expect.poll(()=>refreshed).toBe(1);
  await expect(page.getByRole("status").filter({hasText:"Available checks have been refreshed"})).toBeVisible();
  expect(state.errors).toEqual([]);
  await screenshot(page,testInfo,"controller-check-settings");
});

test("dependent method settings select the matching quality measure and direction", async ({page},testInfo) => {
  const schema={type:"object",additionalProperties:false,properties:{
    task:{type:"string",title:"Task",default:"classification",enum:["classification","regression"],description:"Choose class prediction or numeric prediction."},
    measure:{type:"string",title:"Quality measure",default:"accuracy",enum:["accuracy","rmse"],description:"The metric used by the final quality check."},
    direction:{type:"string",title:"Limit direction",default:"gte",enum:["gte","lte"],description:"Higher accuracy is better; lower error is better."},
    rate:{type:"number",title:"Update size",default:.001,description:"An independently edited training value."},
  },allOf:[
    {if:{properties:{task:{const:"regression"}},required:["task"]},then:{properties:{measure:{const:"rmse"}}},else:{properties:{measure:{const:"accuracy"}}}},
    {if:{properties:{measure:{const:"rmse"}},required:["measure"]},then:{properties:{direction:{const:"lte"}}},else:{properties:{direction:{const:"gte"}}}},
  ]};
  const operation={type:"runtime.fixture.dependent",label:"Method and quality settings",description:"Follow declared parameter dependencies.",inputs:[],output:"report",
    fields:[{key:"parameters",type:"schema",label:"Settings",schema,default:{task:"classification",measure:"accuracy",direction:"gte",rate:.007}}]};
  const state=await fixture(page,"training_operator",[operation]);
  state.drafts.push({id:"dependent-settings",revision:1,output_name:"Dependent method settings · interface fixture",gpu_budget_hours:0,
    graph:{nodes:[{id:"method",type:operation.type,position:{x:0,y:0},settings:{parameters:operation.fields[0].default}}],edges:[]}});
  await page.goto("/training");
  await page.getByRole("button",{name:"New run",exact:true}).click();
  await page.getByLabel("Open a saved draft",{exact:true}).selectOption("dependent-settings");
  await page.getByRole("combobox",{name:/^Task/}).selectOption({label:"regression"});
  await page.getByRole("button",{name:"Save draft",exact:true}).click();
  await expect.poll(()=>state.drafts[0].graph.nodes[0].settings.parameters).toEqual({task:"regression",measure:"rmse",direction:"lte",rate:.007});
  expect(state.errors).toEqual([]);
  await screenshot(page,testInfo,"dependent-method-quality-settings");
});

test("workspace release selects a completed run without a native image", async ({page},testInfo) => {
  const release={type:"release_workspaces",label:"Release completed workspace copies",category:"storage",
    description:"Keep checked models and logs on storage.",inputs:[{key:"after",type:"artifact",multiple:true}],output:"report",
    fields:[{key:"enabled",type:"boolean",label:"Release local working copies",default:true,help:"Keep failed attempts for recovery."},
      {key:"options",type:"schema",label:"Release scope",default:{source_run:""},
        schema:{type:"object",additionalProperties:false,properties:{
          source_run:{type:"string",title:"Completed run",description:"Select a completed run, or use this workflow.",default:"",
            "x-naim-resource":{collection:"completed_runs",allow_empty:true,empty_label:"This workflow"}}}}}]};
  const state=await fixture(page,"training_operator",[release]);
  await page.route("**/api/v1/training/resources",route=>route.fulfill({contentType:"application/json",body:JSON.stringify({completed_runs:[{id:"completed-source",name:"Checked speech sample"}]})}));
  state.drafts.push({id:"workspace-maintenance",revision:1,output_name:"Release checked working copies · interface fixture",gpu_budget_hours:0,
    graph:{nodes:[{id:"release",type:release.type,settings:{enabled:true,options:{source_run:""}},position:{x:0,y:0}}],edges:[]}});
  await page.goto("/training");
  await page.getByRole("button",{name:"New run",exact:true}).click();
  await page.getByLabel("Open a saved draft",{exact:true}).selectOption("workspace-maintenance");
  const enabled=page.getByRole("checkbox",{name:"Release local working copies",exact:true});
  await expect(enabled).toBeChecked();
  await enabled.uncheck();
  await page.getByRole("button",{name:"Save draft",exact:true}).click();
  await expect.poll(()=>state.drafts[0].graph.nodes[0].settings.enabled).toBe(false);
  await enabled.check();
  const selector=page.getByRole("combobox",{name:/^Completed run/});
  await expect(selector.getByRole("option",{name:"This workflow",exact:true})).toHaveCount(1);
  await selector.selectOption({label:"Checked speech sample"});
  await page.getByRole("button",{name:"Save draft",exact:true}).click();
  await expect.poll(()=>state.drafts[0].graph.nodes[0].settings.options.source_run).toBe("completed-source");
  await expect(page.getByText("Native runtime image",{exact:true})).toHaveCount(0);
  await expect(page.getByText("Time limit per workspace",{exact:true})).toHaveCount(0);
  expect(state.errors).toEqual([]);
  await screenshot(page,testInfo,"workspace-maintenance-scope");
});

test("workspace release shows verified progress and preserved attempts", async ({page},testInfo) => {
  const release={type:"release_workspaces",label:"Release completed workspace copies",description:"Retain checked results and logs.",inputs:[],output:"report",fields:[]};
  const state=await fixture(page,"training_operator",[release]);
  const graph={nodes:[{id:"release",type:release.type,settings:{},position:{x:0,y:0}}],edges:[]};
  state.runs.push({id:"workspace-progress",kind:"run",output_name:"Checked file release · interface fixture",status:"running",graph,budget:{limit_hours:0},
    stages:[{key:"release",label:release.label,status:"running",release_progress:{completed:2,total:3,retained:1}}]});
  await page.goto("/training?run=workspace-progress");
  const progress=page.getByRole("region",{name:"Workspace release progress",exact:true});
  await expect(progress).toContainText("2 of 3 workspaces released. 1 attempts kept for recovery.");
  await expect(progress.getByRole("progressbar",{name:"Workspace release",exact:true})).toHaveAttribute("value","2");
  await expect(progress.getByRole("progressbar")).toHaveAttribute("max","3");
  expect(state.errors).toEqual([]);
  await screenshot(page,testInfo,"workspace-release-progress");
});

test("action settings select recorded sources on the execution node without entering IDs", async ({ page }, testInfo) => {
  const source = { type:"runtime.example.adopt", label:"Import recorded files", category:"source",
    description:"Use a completed source on its execution node.", inputs:[], output:"dataset",
    outputs:[{key:"output",type:"dataset",label:"Checked data"}], fields:[
      {key:"node_name",label:"Execution node",type:"node",default:"",help:"The node that has these files."},
      {key:"parameters",label:"Operation settings",type:"schema",default:{},schema:{type:"object",
        properties:{candidate:{type:"string",title:"Completed native source",description:"Select a recorded dataset copy.",
          "x-naim-resource":{collection:"native_sources",match_parameter:{node_name:"node_name"}}}},
        required:["candidate"],additionalProperties:false}}
    ] };
  const state = await fixture(page,"training_operator",[source]);
  await page.route("**/api/v1/training/resources",route=>route.fulfill({contentType:"application/json",body:JSON.stringify({
    native_sources:[{id:"native-copy:storage",name:"English speech",node_name:"store01"},
      {id:"native-copy:compute",name:"English speech",node_name:"buildhost"}],datasets:[],models:[]})}));
  await page.goto("/training");
  await page.getByRole("button",{name:"New run",exact:true}).click();
  await page.getByRole("button",{name:"Create empty workflow",exact:true}).click();
  await page.getByRole("button",{name:"Add action",exact:true}).click();
  await page.getByRole("region",{name:"Action catalogue",exact:true}).getByRole("button",{name:/^Import recorded files/}).click();
  const sourceField=page.getByRole("combobox",{name:/^Completed native source/});
  await expect(sourceField.getByRole("option",{name:"English speech · store01",exact:true})).toHaveCount(1);
  await page.getByLabel("Execution node",{exact:true}).selectOption("buildhost");
  await expect(sourceField.getByRole("option",{name:"English speech · store01",exact:true})).toHaveCount(0);
  await sourceField.selectOption({label:"English speech · buildhost"});
  await page.getByRole("button",{name:"Save draft",exact:true}).click();
  await expect.poll(()=>state.drafts[0]?.graph?.nodes?.[0]?.settings?.parameters?.candidate).toBe("native-copy:compute");
  await expect(sourceField.getByRole("option",{name:"English speech · buildhost",exact:true})).toHaveJSProperty("selected",true);
  expect(state.errors).toEqual([]);
  await screenshot(page,testInfo,"recorded-source-action-settings");
});

test("operator edits record file patterns by source split", async ({page},testInfo) => {
  const schema={type:"object",properties:{record_files:{type:"object",title:"Record files by source split",
    description:"Select relative record file patterns. Media assets stay outside the record parser.",
    additionalProperties:{type:"array",items:{type:"string",minLength:1},minItems:1},default:{train:["records/train-*.jsonl"]}}},additionalProperties:false};
  const source={type:"runtime.files.prepare",label:"Prepare training dataset",description:"Prepare checked record splits.",inputs:[],outputs:[{key:"dataset",type:"dataset",label:"Prepared data"}],
    fields:[{key:"parameters",label:"Preparation settings",type:"schema",default:{},schema,help:"Prepare a versioned dataset."}]};
  const state=await fixture(page,"training_operator",[source]);
  state.drafts.push({id:"record-patterns",revision:1,output_name:"Record file selection · interface fixture",gpu_budget_hours:0,
    graph:{nodes:[{id:"prepare",type:source.type,position:{x:0,y:0},settings:{parameters:{record_files:{train:["records/train-*.jsonl"]}}}}],edges:[]}});
  await page.goto("/training");
  await page.getByRole("button",{name:"New run",exact:true}).click();
  await page.getByLabel("Open a saved draft",{exact:true}).selectOption("record-patterns");
  const pattern=page.locator('input[id$="record_files_train_0"]');
  await expect(pattern).toHaveValue("records/train-*.jsonl");
  await pattern.fill("records/learning-*.jsonl");
  await page.getByRole("button",{name:"Save draft",exact:true}).click();
  await expect.poll(()=>state.drafts[0].graph.nodes[0].settings.parameters.record_files.train).toEqual(["records/learning-*.jsonl"]);
  await page.getByRole("button",{name:"Explain Record files by source split",exact:true}).click();
  await expect(page.getByRole("dialog",{name:"Record files by source split explanation"})).toContainText("Media assets");
  await page.keyboard.press("Escape");
  await pattern.scrollIntoViewIfNeeded();
  await screenshot(page,testInfo,"dataset-record-file-patterns",{fullPage:false});
  expect(state.errors).toEqual([]);
});

test("operator builds a custom workflow without a model-specific template or GPU allowance", async ({ page }, testInfo) => {
  const source = { type:"runtime.example.source", label:"Get recorded data", description:"Import checked input files.",
    inputs:[], outputs:[{key:"data",type:"dataset",label:"Checked data"}], output:"dataset", fields:[] };
  const state = await fixture(page,"training_operator",[source]);
  let releasePlans;
  const plansReady = new Promise(resolve => { releasePlans = resolve; });
  await page.route("**/api/v1/training/plans", async route => {
    await plansReady;
    await route.fulfill({contentType:"application/json",body:JSON.stringify({plans:[]})});
  });
  await page.goto("/training");
  await page.getByRole("button",{name:"New run",exact:true}).click();
  await expect(page.getByRole("status").filter({hasText:"Loading workflow templates…"})).toBeVisible();
  await expect(page.getByText("No plan templates are registered.",{exact:false})).toHaveCount(0);
  await screenshot(page,testInfo,"custom-workflow-methods-loading");
  releasePlans();
  await page.getByRole("button",{name:"Create empty workflow",exact:true}).click();
  await expect(page.getByLabel("Run name",{exact:true})).toBeVisible();
  expect(state.drafts[0].gpu_budget_hours).toBe(0);
  expect(state.drafts[0].graph).toEqual({nodes:[],edges:[]});
  await expect(page.getByRole("button",{name:"Start workflow",exact:true})).toBeDisabled();
  await expect(page.getByText("Select Add action to start this workflow.",{exact:true})).toBeVisible();
  expect((await page.locator(".wf-editor").boundingBox()).height).toBeLessThan(180);
  await screenshot(page,testInfo,"custom-empty-workflow");
  await page.getByRole("button",{name:"Add action",exact:true}).click();
  await page.getByRole("region",{name:"Action catalogue",exact:true}).getByRole("button",{name:/^Get recorded data/}).click();
  await page.getByLabel("Action name",{exact:true}).fill("Recorded dataset");
  await page.getByRole("button",{name:"Save draft",exact:true}).click();
  await expect.poll(()=>state.drafts[0].graph.nodes.map(node=>node.label)).toEqual(["Recorded dataset"]);
  await expect(page.getByRole("heading",{name:"Recorded dataset",exact:true})).toBeVisible();
  await page.getByRole("button",{name:"Graph",exact:true}).click();
  await expect.poll(async()=>page.locator(".wf-canvas").evaluate(canvas=>{
    const node=canvas.querySelector(".react-flow__node");
    if(!node) return false;
    const bounds=canvas.getBoundingClientRect(), box=node.getBoundingClientRect();
    return box.width>120 && box.left>=bounds.left && box.right<=bounds.right && box.top>=bounds.top && box.bottom<=bounds.bottom;
  })).toBe(true);
  await screenshot(page,testInfo,"custom-named-workflow");
  expect(state.errors).toEqual([]);
});

test("operator can connect several artifacts to one declared input and remove one", async ({ page }, testInfo) => {
  const source = { type:"runtime.example.source", label:"Source dataset", description:"Get checked data.", inputs:[],
    outputs:[{key:"data",type:"dataset",label:"Checked records"}], output:"dataset", fields:[] };
  const target = { type:"runtime.example.combine", label:"Combine sources", description:"Use several checked sources.",
    inputs:[{key:"sources",type:"dataset",label:"Source datasets",multiple:true,required:true}],
    outputs:[{key:"dataset",type:"dataset",label:"Mixture"}], output:"dataset", fields:[] };
  const state = await fixture(page,"training_operator",[source,target]);
  state.drafts.push({id:"multiple-inputs",revision:1,output_name:"Several source datasets",gpu_budget_hours:0,
    graph:{nodes:[{id:"first",type:source.type,label:"First source",position:{x:0,y:0},settings:{}},
      {id:"second",type:source.type,label:"Second source",position:{x:0,y:260},settings:{}},
      {id:"combine",type:target.type,position:{x:380,y:130},settings:{}}],edges:[]}});
  await page.goto("/training");
  await page.getByRole("button",{name:"New run",exact:true}).click();
  await page.getByLabel("Open a saved draft",{exact:true}).selectOption("multiple-inputs");
  await page.getByRole("button",{name:"Graph",exact:true}).click();
  await page.locator('.react-flow__node[data-id="combine"]').click();
  const choices=page.getByRole("group",{name:"Source datasets connections",exact:true});
  await choices.getByRole("checkbox",{name:"First source Checked records"}).check();
  await choices.getByRole("checkbox",{name:"Second source Checked records"}).check();
  await page.getByRole("button",{name:"Save draft",exact:true}).click();
  await expect.poll(()=>state.drafts[0].graph.edges.length).toBe(2);
  await expect(page.locator(".react-flow__edge-path")).toHaveCount(2);
  await screenshot(page,testInfo,"multiple-artifact-inputs");
  await choices.getByRole("checkbox",{name:"First source Checked records"}).uncheck();
  await page.getByRole("button",{name:"Save draft",exact:true}).click();
  await expect.poll(()=>state.drafts[0].graph.edges.map(edge=>edge.source)).toEqual(["second"]);
  await expect(choices.getByRole("checkbox",{name:"Second source Checked records"})).toBeChecked();
  expect(state.errors).toEqual([]);
});

test("stopped workflows continue pending actions through keyboard control", async ({page},testInfo) => {
  const state = await fixture(page, "training_operator");
  const graph = {nodes:[{id:"prepare",type:"prepare_dataset",label:"Prepared source",settings:{},position:{x:0,y:0}},
    {id:"train",type:"train",label:"Pending training",settings:{},position:{x:360,y:0}}],edges:[]};
  const run = {id:"pending-run",kind:"run",output_name:"Continue prepared work · interface fixture",status:"stopped",control:"stopped",
    can_continue:true,graph,budget:{limit_hours:1},completed_stages:1,total_stages:2,stages:[
      {key:"prepare",label:"Prepared source",status:"completed",job_ids:["saved-preparation"]},
      {key:"train",label:"Pending training",status:"pending",job_ids:[]}]};
  state.runs.push(run);
  let continued = 0;
  await page.route("**/api/v1/training/runs/pending-run/resume", async route => {
    continued += 1;
    Object.assign(run, {status:"queued",control:"running",can_continue:false});
    await route.fulfill({status:200,contentType:"application/json",body:JSON.stringify({run})});
  });
  await page.goto("/training?run=pending-run");
  const button = page.getByRole("button", {name:"Continue workflow",exact:true});
  await expect(button).toBeEnabled();
  await expect(button).toHaveAccessibleDescription("Continue with actions that have not started. Completed results stay saved.");
  await expect(page.getByRole("region", {name:"Selected training run",exact:true})).toBeFocused();
  await button.focus();
  await expect(button).toBeFocused();
  await screenshot(page,testInfo,"continue-pending-workflow");
  await page.keyboard.press("Enter");
  await expect(button).toHaveCount(0);
  expect(continued).toBe(1);
  expect(run.stages[0].job_ids).toEqual(["saved-preparation"]);
  expect(run.stages[0].status).toBe("completed");
  expect(state.errors).toEqual([]);
});

test("interrupted computation keeps action recovery instead of whole-workflow continuation", async ({page}) => {
  const state = await fixture(page, "training_operator");
  state.runs.push({id:"interrupted-run",kind:"run",output_name:"Interrupted work · interface fixture",status:"stopped",can_continue:false,
    graph:{nodes:[{id:"train",type:"train",label:"Interrupted training",settings:{},position:{x:0,y:0}}],edges:[]},
    budget:{limit_hours:1},completed_stages:0,total_stages:1,
    stages:[{key:"train",label:"Interrupted training",status:"stopped",job_ids:["stopped-training"]}]});
  await page.goto("/training?run=interrupted-run");
  await expect(page.getByText("Select an interrupted action to choose recovery.",{exact:true})).toBeVisible();
  await expect(page.getByRole("button",{name:"Continue workflow",exact:true})).toHaveCount(0);
  expect(state.errors).toEqual([]);
});

test("graph dimensions settle through repeated layout changes", async ({page},testInfo) => {
  const state=await fixture(page);
  const graph={nodes:["model","train","publish"].map((type,index)=>({id:type,type,position:{x:index*360,y:0},settings:{},label:`${type} · Long measured action label with several lines of text`})),edges:[]};
  state.runs.push({id:"measured-run",kind:"run",output_name:"Graph resize · interface fixture",graph,status:"running",budget:{limit_hours:1},stages:graph.nodes.map(node=>({key:node.id,label:node.label,status:"pending"}))});
  await page.goto("/training?run=measured-run");
  await page.getByRole("button",{name:"Graph",exact:true}).click();
  await expect(page.locator(".react-flow__node")).toHaveCount(3);
  for (const width of [810,768,1024,810,768,834,1024,810]) {
    await page.setViewportSize({width,height:1080});
    await page.evaluate(()=>new Promise(resolve=>requestAnimationFrame(()=>requestAnimationFrame(resolve))));
  }
  await expect.poll(()=>page.locator(".react-flow__node").evaluateAll(nodes=>nodes.every(node=>node.getBoundingClientRect().width>0 && node.getBoundingClientRect().height>0))).toBe(true);
  await page.locator(".wf-canvas").scrollIntoViewIfNeeded();
  await screenshot(page,testInfo,"workflow-measurement-stability",{fullPage:false});
  expect(state.errors).toEqual([]);
});

test("run reads recover after temporary allocation errors without stale alerts", async ({ page }, testInfo) => {
  const state = await fixture(page);
  const run = { id: "retry-run", output_name: "Recovered experiment", status: "running", budget: { limit_hours: 2 }, graph: { nodes: [], edges: [] }, stages: [] };
  state.runs.push(run);
  let requests = 0;
  await page.route("**/api/v1/training/runs/retry-run/snapshot", async route => {
    requests++;
    if (requests === 1 || requests === 3)
      return route.fulfill({ status: 500, contentType: "application/json", body: JSON.stringify({ error: { message: "std::bad_alloc" } }) });
    return route.fulfill({ contentType: "application/json", body: JSON.stringify({ run }) });
  });
  await page.clock.install();
  await page.goto("/training?run=retry-run");
  await expect(page.getByRole("alert").filter({ hasText: "std::bad_alloc" })).toBeVisible();
  await screenshot(page, testInfo, "training-read-temporary-error");
  await page.clock.runFor(5000);
  await expect(page.getByLabel("Run name", { exact: true })).toHaveValue(run.output_name);
  await expect(page.getByRole("alert").filter({ hasText: "std::bad_alloc" })).toHaveCount(0);
  await page.clock.runFor(5000);
  await expect(page.getByRole("alert").filter({ hasText: "std::bad_alloc" })).toBeVisible();
  await page.clock.runFor(5000);
  await expect(page.getByRole("alert").filter({ hasText: "std::bad_alloc" })).toHaveCount(0);
  expect(requests).toBe(4);
  expect(state.errors).toEqual([]);
  await screenshot(page, testInfo, "training-read-recovered");
});

test("slow run snapshots do not overlap and polling continues after a response", async ({ page }) => {
  const state = await fixture(page);
  const run = { id: "slow-run", output_name: "Slow response experiment", status: "running", budget: { limit_hours: 2 }, graph: { nodes: [], edges: [] }, stages: [] };
  state.runs.push(run);
  let requests = 0;
  let release;
  const delayed = new Promise(resolve => { release = resolve; });
  await page.route("**/api/v1/training/runs/slow-run/snapshot", async route => {
    requests++;
    if (requests === 1) await delayed;
    await route.fulfill({ contentType: "application/json", body: JSON.stringify({ run }) });
  });
  await page.clock.install();
  await page.goto("/training?run=slow-run");
  await expect.poll(() => requests).toBe(1);
  await page.clock.runFor(15000);
  expect(requests).toBe(1);
  release();
  await expect(page.getByLabel("Run name", { exact: true })).toHaveValue(run.output_name);
  // Rendering the response can precede the mounted view's polling effect.
  // Advance until its next request, rather than assuming a timer origin.
  await expect.poll(async () => {
    await page.clock.runFor(1000);
    return requests;
  }).toBe(2);
  expect(state.errors).toEqual([]);
});

test("history waits for its first response before showing an empty state", async ({ page }) => {
  const state = await fixture(page);
  state.runs.push({ id: "delayed-history", kind: "run", output_name: "Recorded experiment", status: "completed", completed_stages: 2, total_stages: 2 });
  let release;
  const pending = new Promise(resolve => { release = resolve; });
  await page.route(/\/api\/v1\/training\/runs(?:\?.*)?$/, async route => {
    expect(new URL(route.request().url()).searchParams.get("view")).toBe("summary");
    await pending;
    await route.fulfill({ contentType: "application/json", body: JSON.stringify({ runs: state.runs }) });
  });
  await page.goto("/training");
  await expect(page.getByText("Loading training runs…", { exact: true })).toBeVisible();
  await expect(page.getByText("No training runs. Select New run to build a workflow.", { exact: true })).toHaveCount(0);
  await expect(page.getByText("0 of 0 runs", { exact: true })).toHaveCount(0);
  release();
  await expect(page.getByRole("button", { name: /Recorded experiment/ })).toBeVisible();
  await expect(page.getByText("1 of 1 runs", { exact: true })).toBeVisible();
});

test("run blocks move independently of frozen settings and survive progress updates and reload", async ({ page, browserName }, testInfo) => {
  const state = await fixture(page);
  const graph = { nodes: ["model", "dataset"].map((type, index) => ({ id: type, type, position: { x: index * 360, y: 0 }, settings: {} })), edges: [] };
  const original = JSON.stringify(graph);
  const run = { id: "movable-run", kind: "run", output_name: "Arrange a running experiment", graph, status: "running", budget: { limit_hours: 2 }, stages: graph.nodes.map(node => ({ key: node.id, label: node.type, status: "pending" })) };
  state.runs.push(run);
  const writes = [];
  page.on("request", request => { if (request.url().includes("/training/") && request.method() !== "GET") writes.push(request.url()); });
  await page.goto("/training?run=movable-run");
  await page.getByRole("button", { name: "Graph", exact: true }).click();
  await page.getByRole("button", { name: "Expand editor", exact: true }).click();
  const node = page.locator('.react-flow__node[data-id="model"]');
  await expect(node).toHaveClass(/draggable/);
  await expect.poll(() => page.locator(".wf-canvas").evaluate(canvas => {
    const bounds = canvas.getBoundingClientRect();
    return [...canvas.querySelectorAll(".react-flow__node")].every(element => {
      const box = element.getBoundingClientRect();
      return box.left >= bounds.left && box.right <= bounds.right && box.top >= bounds.top && box.bottom <= bounds.bottom;
    });
  })).toBe(true);
  const position = () => node.evaluate(element => { const matrix = new DOMMatrix(getComputedStyle(element).transform); return { x: matrix.m41, y: matrix.m42 }; });
  const initial = await position();
  const title = node.locator(".wf-node-title");
  await title.evaluate(element => element.scrollIntoView({ block: "center" }));
  const box = await title.boundingBox();
  const start = { x: box.x + box.width / 2, y: box.y + box.height / 2 };
  if (browserName === "chromium" && testInfo.project.use.hasTouch) {
    const input = await page.context().newCDPSession(page);
    await input.send("Input.dispatchTouchEvent", { type: "touchStart", touchPoints: [start] });
    for (let step = 1; step <= 8; step++) await input.send("Input.dispatchTouchEvent", { type: "touchMove", touchPoints: [{ x: start.x + 45 * step / 8, y: start.y + 75 * step / 8 }] });
    await input.send("Input.dispatchTouchEvent", { type: "touchEnd", touchPoints: [] });
    await input.detach();
  } else {
    await page.mouse.move(start.x, start.y);
    await page.mouse.down();
    await page.mouse.move(start.x + 45, start.y + 75, { steps: 8 });
    await page.mouse.up();
  }
  await expect.poll(position).not.toEqual(initial);
  const moved = await position();
  run.status = "completed";
  run.stages.forEach(stage => { stage.status = "completed"; });
  await page.waitForResponse(async response => response.url().includes("/runs/movable-run/snapshot") && (await response.json()).run.status === "completed");
  await expect(node.locator(".wf-status")).toHaveText("completed", { timeout: 10000 });
  expect(await position()).toEqual(moved);
  await expect(page.getByLabel("Run name", { exact: true })).toBeDisabled();
  await expect(page.getByLabel("Model", { exact: true })).toBeDisabled();
  await expect(page.getByRole("button", { name: "Add action", exact: true })).toHaveCount(0);
  await expect(node.locator(".react-flow__handle.connectable")).toHaveCount(0);
  await screenshot(page, testInfo, "workflow-run-arranged");
  await page.reload();
  await page.getByRole("button", { name: "Graph", exact: true }).click();
  await expect.poll(position).toEqual(moved);
  await page.getByRole("button", { name: "Arrange", exact: true }).focus();
  await page.keyboard.press("Enter");
  await expect.poll(position).toEqual(initial);
  expect(JSON.stringify(graph)).toBe(original);
  expect(writes).toEqual([]);
  expect(state.errors).toEqual([]);
});

async function fixture(page, role = "admin", extraBlocks = []) {
  const budgets = []; const drafts = []; const deliveries = []; const errors = []; const runs = []; const executionJobs = []; const recoveries = []; const node = { node_name: "buildhost", session_state: "connected", storage_root: "/compute", capabilities: { storage_root: "/compute" }, capacity_summary: { gpu_count: 1 } };
  const prepared = { id: "prepared-version", output_name: "Verified English speech · v1", method: "dataset_prepare", status: "completed", created_at: "2026-10-15 10:00:00", training_config: {}, result: { inspection: { valid: true, splits: { train: {}, validation: {}, test: {}, "accented-test": {} } }, dataset_artifact: { version: "english-v1", storage_node_name: "store01", manifest_sha256: "abc" } } };
  let email = { email: "operator@example.com", configured: true, enabled: true, transport_ready: true, event_types: ["*"], severities: ["error", "critical"], recoveries: true };
  // The signed-in user owns each run that does not name another owner.
  const owned = (run) => run && { owner_user_id: 7, ...run };
  page.on("pageerror", (error) => errors.push(error.message));
  await page.route("**/api/v1/**", async (route) => {
    const url = new URL(route.request().url()); const path = url.pathname; const method = route.request().method();
    const reply = (data, status = 200) => route.fulfill({ status, contentType: "application/json", body: JSON.stringify(data) });
    if (path.endsWith("/stream")) return route.fulfill({ contentType: "text/event-stream", body: "" });
    if (path.endsWith("/auth/state")) return reply({ authenticated: true, setup_required: false, user: { id: 7, username: "operator", role } });
    if (path.endsWith("/hostd/hosts")) return reply({ hosts: [node], items: [node] });
    if (path.endsWith("/host-observations")) return reply({ observations: [{ node_name: "buildhost", gpu_telemetry: { devices: [{ gpu_device: "0", name: "CUDA GPU", free_vram_mb: 95000 }] } }] });
    if (path.endsWith("/dashboard")) return reply({ plane: { total: 0 }, runtime: {}, rollout: {}, alerts: {} });
    if (path.endsWith("/model-library")) return reply({ items: [{ path: "/models/base", name: "Speech encoder", node_name: "buildhost" }], roots: [], nodes: [node] });
    if (path.endsWith("/training/budgets")) {
      if (method === "POST") {
        const input = route.request().postDataJSON();
        const budget = { id:`budget-${budgets.length + 1}`, ...input, used_hours:0, reserved_hours:0, remaining_hours:input.limit_hours };
        budgets.push(budget); return reply({ budget }, 201);
      }
      return reply({ budgets });
    }
    if (path.includes("/training/budgets/")) {
      const budget = budgets.find(item => path.split("/training/budgets/")[1].split("/")[0] === item.id);
      if (path.endsWith("/leases")) return reply({ leases:budget.allocations || [] });
      if (path.endsWith("/history")) return reply({ changes:budget.changes || [] });
      if (method === "PUT") {
        budget.changes = [{ id:1, actor_username:"operator", event:"increased", at_ms:1792285324000,
            previous_hours:budget.limit_hours, limit_hours:route.request().postDataJSON().limit_hours }];
        Object.assign(budget, route.request().postDataJSON());
        budget.remaining_hours = budget.limit_hours - budget.used_hours - budget.reserved_hours;
      }
      return reply({ budget });
    }
    if (path.endsWith("/training/presets")) return reply({ presets: [] });
    if (path.endsWith("/training/jobs")) return reply({ jobs: [prepared] });
    if (path.endsWith("/training/runs")) return reply({ runs: runs.map(owned) });
    if (path.includes("/training/runs/") && path.endsWith("/snapshot")) return reply({ run: owned(runs[0]) });
    if (path.includes("/training/runs/") && path.endsWith("/recover")) { recoveries.push(route.request().postDataJSON()); return reply({ run: owned(runs[0]) }); }
    if (path.includes("/training/runs/")) return reply({ run: owned(runs[0]) });
    if (path.includes("/training/jobs/")) {
      const id = path.split("/training/jobs/")[1].split("/")[0]; const job = executionJobs.find((j) => j.id === id);
      if (path.endsWith("/metrics")) return reply({ events: [{ sequence: 11999, payload: { step: 0, eval_loss: 1, eval_wer: .2, eval_cer: .1, eval_source_a_wer: .2, eval_source_b_wer: .21, eval_source_c_wer: .22, eval_source_d_wer: .23, eval_source_e_wer: .24, eval_source_f_wer: .25 } }, { sequence: 12000, payload: { step: 78000, loss: .5, elapsed_seconds: 900, ts: 1792051200 } }] });
      if (path.endsWith("/logs") || path.endsWith("/events")) return reply({ events: [{ sequence: 12001, payload: { phase: "training", message: "Execution fixture progress", ts: 1792051200 } }] });
      if (job) return reply({ job });
    }
    if (path.endsWith("/training/resources")) return reply({ gpu_nodes: ["buildhost"], checkpoint_jobs: [{ id: "bounded-source", name: "Bounded speech reader", node_name: "buildhost", checkpoints: [{ step: 100 }, { step: 200 }] }], datasets: [{ id: prepared.id, name: prepared.output_name, artifact: prepared.result.dataset_artifact, inspection: prepared.result.inspection }], models: [{ id: "base:encoder", name: "Speech encoder", path: "/models/base", node_name: "buildhost" }, { id: "reader:previous", job_id: "previous", name: "Selected reader", path: "/models/base", node_name: "buildhost", training_config: { decoder: "word_embeddings", reader_layers: 12, learning_rate: .00003, selection_metric: "fleurs_wer", feature_cache_paths: ["/cache/libri", "/cache/fleurs"], dataset_root: "/old/data", gpu_budget_hours: 16, max_runtime_seconds: 60 } }] });
    if (path.endsWith("/training/blocks")) return reply({ ...catalogue, blocks: [...catalogue.blocks, ...extraBlocks] });
    if (path.endsWith("/training/drafts")) {
      if (method === "POST") { const draft = { ...route.request().postDataJSON(), id: `draft-${drafts.length + 1}`, revision: 1 }; drafts.unshift(draft); return reply({ draft }, 201); }
      return reply({ drafts });
    }
    if (path.includes("/training/drafts/")) {
      const [id, action] = path.split("/training/drafts/")[1].split("/"); const draft = drafts.find((d) => d.id === id);
      if (method === "PATCH") { const next = route.request().postDataJSON(); if (next.revision !== draft.revision) return reply({ message: "Draft changed" }, 409); Object.assign(draft, next, { revision: draft.revision + 1 }); return reply({ draft }); }
      if (action === "validate") return reply({ validation: { ok: false, errors: [{ block_id: "dataset", message: "Select a verified dataset version." }] } });
      return reply({ draft });
    }
    if (path.endsWith("/me/notifications/email/catalog")) return reply({ items: [{ id: "training.completed", category: "training", type: "completed" }] });
    if (path.endsWith("/me/notifications/email/deliveries")) return reply({ items: deliveries });
    if (path.endsWith("/me/notifications/email/test")) { deliveries.push({ id: "test", title: "Notification test", status: "pending", attempts: 0, created_unix: 1792051200 }); return reply({ status: "queued" }); }
    if (path.endsWith("/me/notifications/email")) { if (method === "PUT") email = { ...email, ...route.request().postDataJSON() }; return reply(email); }
    return reply({ items: [], nodes: [], groups: [], skills: [], events: [] });
  });
  await page.addInitScript(axe.source);
  return { budgets, drafts, errors, runs, executionJobs, recoveries };
}
async function screenshot(page, testInfo, name, options = {}) {
  if (!gallery) return; await mkdir(gallery, { recursive: true }); await page.screenshot({ path: join(gallery, `${testInfo.project.name}-${name}.png`), fullPage: options.fullPage ?? !(await page.locator("dialog[open]").count()) });
}

test("graph measurements survive draft saves, result panels and viewport changes", async ({ page }, testInfo) => {
  await page.addInitScript(() => {
    const Observer=window.ResizeObserver;const pending=[];
    window.pauseGraphMeasurements=false;
    window.flushGraphMeasurements=()=>{window.pauseGraphMeasurements=false;pending.splice(0).forEach(callback=>callback());};
    window.ResizeObserver=class extends Observer {
      constructor(callback) { super((entries,observer)=>{
        if(window.pauseGraphMeasurements&&entries.some(entry=>entry.target.matches(".react-flow__node"))) pending.push(()=>callback(entries,observer));
        else callback(entries,observer);
      }); }
    };
  });
  const state = await fixture(page);
  await page.route("**/api/v1/training/drafts/*/estimate", route => route.fulfill({contentType:"application/json",body:JSON.stringify({revision:state.drafts[0].revision,estimate:{explanation:"Configured limits.",gpu_hour_cap:1,budget_hours:2,serial_duration_cap_minutes:60,budget_covers_all_caps:true,actions:[]}})}));
  await page.goto("/training");
  await page.getByRole("button",{name:"New run",exact:true}).click();
  await page.getByRole("button",{name:"Create speech workflow",exact:true}).click();
  await page.getByRole("button",{name:"Graph",exact:true}).click();
  const editor=page.getByRole("region",{name:"Training workflow",exact:true});
  const visibleNodes=()=>editor.locator(".react-flow__node").evaluateAll(nodes=>nodes.length===6&&nodes.every(node=>getComputedStyle(node).visibility==="visible"));
  await expect.poll(visibleNodes).toBe(true);
  // Background tabs can delay observer callbacks. Existing geometry must remain visible.
  await page.evaluate(()=>{window.pauseGraphMeasurements=true;});
  await editor.getByRole("textbox",{name:"Run name",exact:true}).fill("Measured graph");
  await editor.getByRole("button",{name:"Save draft",exact:true}).click();
  await expect(editor.getByRole("status").filter({hasText:/^Saved$/})).toBeVisible();
  await editor.getByRole("button",{name:"Estimate resources",exact:true}).click();
  await expect(editor.getByRole("region",{name:"Training resource estimate"})).toBeVisible();
  await expect.poll(visibleNodes).toBe(true);
  const old=page.viewportSize();await page.setViewportSize({width:old.width-24,height:old.height});
  await expect.poll(visibleNodes).toBe(true);
  await expect(editor.locator(".react-flow__edge-path")).toHaveCount(state.drafts[0].graph.edges.length);
  expect(state.drafts[0].graph.nodes.every(node=>!node.measured)).toBe(true);
  await page.evaluate(()=>window.flushGraphMeasurements());
  await screenshot(page,testInfo,"graph-measurements");
  expect(state.errors).toEqual([]);
});

test("generated run connections have distinct paths after polling and reload", async ({ page }, testInfo) => {
  const state = await fixture(page);
  const graph = { nodes: [
    { id: "model", type: "model", position: { x: 0, y: 0 }, settings: {} },
    { id: "data", type: "dataset", position: { x: 0, y: 420 }, settings: {} },
    { id: "inputs", type: "verify", position: { x: 340, y: 420 }, settings: {} },
    { id: "training", type: "train", position: { x: 680, y: 0 }, settings: {} },
    { id: "save", type: "publish", position: { x: 1020, y: 0 }, settings: {} },
  ], edges: [
    { source: "model", sourceHandle: "output", target: "training", targetHandle: "model" },
    { source: "data", sourceHandle: "output", target: "inputs", targetHandle: "dataset" },
    { source: "inputs", sourceHandle: "output", target: "training", targetHandle: "dataset" },
    { source: "training", sourceHandle: "output", target: "save", targetHandle: "model" },
  ] };
  const original = JSON.stringify(graph);
  const run = { id: "generated-connections", kind: "run", output_name: "Connected training plan", graph,
    status: "running", budget: { limit_hours: 2 }, stages: graph.nodes.map(node => ({ key: node.id, label: node.type, status: "pending" })) };
  state.runs.push(run);
  const writes = [];
  page.on("request", request => { if (request.url().includes("/training/") && request.method() !== "GET") writes.push(request.url()); });
  await page.goto("/training?run=generated-connections");
  await page.getByRole("button", { name: "Graph", exact: true }).click();
  await page.getByRole("button", { name: "Expand editor", exact: true }).click();
  const paths = page.locator(".react-flow__edge-path");
  await expect(paths).toHaveCount(graph.edges.length);
  const geometry = () => paths.evaluateAll(elements => elements.map(element => element.getAttribute("d")));
  await expect.poll(async () => new Set(await geometry()).size).toBe(graph.edges.length);
  const identities = await page.locator(".react-flow__edge").evaluateAll(elements => elements.map(element => element.dataset.testid));
  expect(new Set(identities).size).toBe(graph.edges.length);
  expect(identities.every(id => id && !id.includes("undefined"))).toBe(true);
  expect(await paths.first().evaluate(element => getComputedStyle(element).vectorEffect)).toBe("non-scaling-stroke");
  await page.locator(".wf-canvas").scrollIntoViewIfNeeded();
  await screenshot(page, testInfo, "generated-run-connections");
  run.stages[0].status = "completed";
  await page.waitForResponse(async response => response.url().includes("/runs/generated-connections/snapshot") && (await response.json()).run.stages[0].status === "completed");
  await expect.poll(async () => new Set(await geometry()).size).toBe(graph.edges.length);
  await page.reload();
  await page.getByRole("button", { name: "Graph", exact: true }).click();
  await expect.poll(async () => new Set(await geometry()).size).toBe(graph.edges.length);
  expect(JSON.stringify(graph)).toBe(original);
  expect(writes).toEqual([]);
  expect(state.errors).toEqual([]);
});

test("graph types match ports and lines while states and parameter types stay distinct", async ({ page }, testInfo) => {
  const types = ["model", "dataset", "features", "parameters", "study", "report", "artifact"];
  const source = { type: "runtime.fixture.outputs", label: "Prepared resources", version: 1, category: "source", description: "Checked resources for a trial.",
    inputs: [], outputs: types.map(type => ({ key: type, type, label: type })), fields: [] };
  const target = { type: "runtime.fixture.inspect", label: "Check trial inputs", version: 1, category: "evaluate", description: "Inspect typed inputs before training.", output: "report",
    inputs: [...types.map(type => ({ key: type, type, label: type })), { key: "after", type: "report", label: "Wait for" }],
    fields: [{ key: "rate", type: "number", label: "Learning rate", default: .001, help: "Optimizer step size." },
      { key: "mode", type: "select", label: "Method", default: "full", options: [["full", "Full training"]], help: "Training method." },
      { key: "settings", type: "schema", label: "Settings", default: { enabled: true }, schema: { type: "object", properties: { enabled: { type: "boolean", title: "Enabled", description: "Enable this check.", default: true } } } }] };
  const state = await fixture(page, "admin", [source, target]);
  const graph = { nodes: [{ id: "source", type: source.type, position: { x: 0, y: 0 }, settings: {} },
    { id: "check", type: target.type, position: { x: 420, y: 0 }, settings: {} },
    { id: "train", type: "train", position: { x: 840, y: 0 }, settings: {} }],
    edges: [...types.map(type => ({ source: "source", sourceHandle: type, target: "check", targetHandle: type })),
      { source: "source", sourceHandle: "report", target: "check", targetHandle: "after" }] };
  state.runs.push({ id: "typed-graph", kind: "run", output_name: "Typed training workflow", graph, status: "running", budget: { limit_hours: 2 },
    stages: [{ key: "source", status: "completed" }, { key: "check", status: "running" }, { key: "train", status: "failed" }] });
  await page.goto("/training?run=typed-graph");
  await page.getByRole("button", { name: "Graph", exact: true }).click();
  await page.getByRole("button", { name: "Expand editor", exact: true }).click();
  await expect(page.locator(".react-flow__edge-path")).toHaveCount(8);
  const colors = [];
  for (const type of [...types, "control"]) {
    const line = page.locator(`.wf-edge-${type} .react-flow__edge-path`);
    const handle = page.locator(`.react-flow__node[data-id="check"] .wf-port-row[data-port="${type === "control" ? "after" : type}"] .react-flow__handle`);
    const color = await line.evaluate(element => getComputedStyle(element).stroke);
    expect(color).toBe(await handle.evaluate(element => getComputedStyle(element).backgroundColor));
    colors.push(color);
  }
  expect(new Set(colors).size).toBe(8);
  const statuses = await page.locator(".wf-node .wf-status").evaluateAll(elements => elements.map(element => getComputedStyle(element).color));
  expect(new Set(statuses).size).toBe(3);
  await page.locator('.react-flow__node[data-id="check"]').click();
  const inspector = page.getByRole("complementary", { name: "Selected action", exact: true });
  for (const label of ["Number", "Choice", "Settings", "On / off"]) await expect(inspector.locator(".wf-field-type").filter({ hasText: label })).toHaveCount(1);
  await page.getByText("Graph legend", { exact: true }).click();
  await expect(page.getByRole("region", { name: "Connection types", exact: true })).toBeVisible();
  expect(await page.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(await page.evaluate(() => document.documentElement.clientWidth));
  const findings = await page.evaluate(async () => (await axe.run(document.querySelector(".wf-dialog"), { runOnly: { type: "tag", values: ["wcag2a", "wcag2aa"] } })).violations.filter(item => ["serious", "critical"].includes(item.impact)));
  expect(findings).toEqual([]);
  await page.getByRole("button", { name: "Exit expanded view", exact: true }).click();
  await page.getByText("Graph legend", { exact: true }).click();
  await screenshot(page, testInfo, "typed-graph-legend");
  await page.getByRole("button", { name: "Expand editor", exact: true }).click();
  await page.locator(".wf-canvas").scrollIntoViewIfNeeded();
  await screenshot(page, testInfo, "typed-graph-connections");
  expect(state.errors).toEqual([]);
});

test("workflow drafts, graph, touch editing and field explanations", async ({ page }, testInfo) => {
  const { drafts, errors } = await fixture(page);
  await page.goto("/training");
  await page.getByRole("button", { name: "New run", exact: true }).click();
  await page.getByRole("button", { name: "Create speech workflow" }).click();
  await expect(page.getByLabel("Run name", { exact: true })).toHaveValue("Speech training");
  await page.getByRole("button", { name: "Graph", exact: true }).click();
  await expect(page.locator(".react-flow__node")).toHaveCount(6);
  await page.getByRole("button", { name: "Expand editor", exact: true }).click();
  await expect(page.getByRole("dialog", { name: "Expanded training editor", exact: true })).toBeVisible();
  await expect.poll(() => page.locator(".wf-canvas").evaluate((canvas) => {
    const bounds = canvas.getBoundingClientRect();
    return [...canvas.querySelectorAll(".react-flow__node")].every((node) => {
      const rect = node.getBoundingClientRect();
      return rect.left >= bounds.left && rect.right <= bounds.right && rect.top >= bounds.top && rect.bottom <= bounds.bottom;
    });
  })).toBe(true);
  await screenshot(page, testInfo, "workflow-graph");
  await page.getByRole("button", { name: "Exit expanded view", exact: true }).click();
  await page.getByRole("button", { name: "Steps", exact: true }).click();
  await page.locator(".wf-step").filter({ hasText: "Train model" }).click();
  await page.getByLabel("Execution node", { exact: true }).selectOption("buildhost");
  await page.getByRole("checkbox", { name: /GPU 0/ }).check();
  await page.getByLabel("Time limit · minutes", { exact: true }).fill("45");
  const explain = page.getByRole("button", { name: "Explain Time limit · minutes", exact: true });
  await explain.click();
  await expect(page.getByRole("dialog", { name: "Time limit · minutes explanation" })).toContainText("GPU-hours");
  await screenshot(page, testInfo, "workflow-help");
  await page.keyboard.press("Escape"); await expect(explain).toBeFocused();
  await page.getByRole("button", { name: "Save draft", exact: true }).click();
  await expect(page.getByRole("status").filter({ hasText: /^Saved$/ })).toBeVisible();
  expect(drafts[0].graph.nodes.find((n) => n.id === "training").settings.max_minutes).toBe(45);
  await page.reload(); await page.getByRole("button", { name: "New run", exact: true }).click();
  await page.getByLabel("Open a saved draft", { exact: true }).selectOption(drafts[0].id);
  await page.getByRole("button", { name: "Steps", exact: true }).click();
  await page.locator(".wf-step").filter({ hasText: "Train model" }).click();
  await expect(page.getByLabel("Time limit · minutes", { exact: true })).toHaveValue("45");
  await page.getByRole("button", { name: "Check plan", exact: true }).click();
  await expect(page.getByRole("alert")).toContainText("Select a verified dataset version");
  await screenshot(page, testInfo, "workflow-validation");
  await page.getByRole("button", { name: "Add action", exact: true }).click();
  await page.getByLabel("Find an action").fill("compare");
  await page.getByRole("button", { name: /Compare results Compare measurements/ }).click();
  await expect(page.locator(".wf-inspector")).toContainText("Compare results");
  const width = await page.evaluate(() => ({ scroll: document.documentElement.scrollWidth, viewport: innerWidth }));
  expect(width.scroll).toBeLessThanOrEqual(width.viewport + 1);
  const violations = await page.evaluate(async () => (await axe.run(document.querySelector(".wf-workspace"), { runOnly: { type: "tag", values: ["wcag2a", "wcag2aa"] } })).violations.filter((item) => ["serious", "critical"].includes(item.impact)));
  expect(violations).toEqual([]); expect(errors).toEqual([]);
});

test("recipient settings are visible in Settings and can queue a test", async ({ page }, testInfo) => {
  const { errors } = await fixture(page); await page.goto("/settings");
  await expect(page.getByRole("heading", { name: "Email notifications", exact: true })).toBeVisible();
  await expect(page.getByLabel("Recipient email")).toHaveValue("operator@example.com");
  await page.getByRole("button", { name: "Send test email", exact: true }).click();
  await expect(page.locator(".email-notifications").getByRole("status")).toContainText("Test queued");
  await screenshot(page, testInfo, "email-settings"); expect(errors).toEqual([]);
});


for (const executionStatus of ["failed", "running"]) test(`interrupted publication keeps retained transfer recovery after a partial response (${executionStatus})`, async ({page}, testInfo) => {
  const source={type:"runtime.files.adopt",label:"Import recorded files",description:"Use checked source files.",inputs:[],outputs:[{key:"data",type:"dataset",label:"Source data"}],fields:[]};
  const state = await fixture(page,"training_operator",[source]);
  const node={id:"source",type:"runtime.files.adopt",label:"Retained source files",position:{x:0,y:0},settings:{node_name:"buildhost",parameters:{}}};
  const report={compute_status:"completed",storage_publication:{node_name:"store01",status:"publishing"}};
  const stage={key:node.id,label:node.label,status:executionStatus,job_id:"retained-source",job:{id:"retained-source",status:"failed",phase:"publishing",result:report},result:report,error_message:"Assignment lease expired during file publication."};
  const run={id:"interrupted-publication",kind:"run",output_name:"Retained file transfer · interface fixture",graph:{nodes:[node],edges:[]},status:executionStatus,completed_stages:0,total_stages:1,budget:{limit_hours:0},stages:[stage]};
  state.runs.push(run);
  state.executionJobs.push(stage.job);
  await page.route("**/training/runs/interrupted-publication/blocks/source/recover",async route=>{
    state.recoveries.push(route.request().postDataJSON());
    return route.fulfill({contentType:"application/json",body:JSON.stringify({run:{...run,stages:[{key:node.id,status:"queued"}]}})});
  });
  await page.goto("/training?run=interrupted-publication");
  const panel=page.getByRole("complementary",{name:"Selected action"});
  const retry=panel.getByRole("button",{name:"Retry file transfer",exact:true});
  await expect(retry).toBeVisible();
  await panel.locator(".wf-recovery").scrollIntoViewIfNeeded();
  await screenshot(page,testInfo,`interrupted-publication-recovery-${executionStatus}`,{fullPage:false});
  await retry.click();
  await expect.poll(()=>state.recoveries.length).toBe(1);
  await expect(retry).toBeVisible();
  expect(state.recoveries[0]).toEqual({action:"retry_transfer"});
  expect(state.errors).toEqual([]);
});

test("active progress, recovery and complete results stay in the same workflow", async ({ page }, testInfo) => {
  const state = await fixture(page);
  const make = (id, type) => ({ id, type, position: { x: ({ model: 0, data: 0, inputs: 330, training: 660, evaluation: 990, save: 1320 })[id], y: id === "data" ? 280 : 0 }, settings: { ...Object.fromEntries(catalogue.blocks.find((b) => b.type === type).fields.map((f) => [f.key, f.default])), node_name: "buildhost", gpu_ids: ["0"] } });
  const graph = { nodes: [make("model", "model"), make("data", "dataset"), make("inputs", "verify"), make("training", "train"), make("evaluation", "evaluate"), make("save", "publish")], edges: [] };
  const job = { id: "workflow-training", method: "ctc_head", node_name: "buildhost", status: "running", phase: "training", training_config: { max_runtime_seconds: 3600 }, connection: { state: "connected" } };
  state.executionJobs.push(job);
  const run = { id: "workflow-fixture", output_name: "Managed speech experiment · execution fixture", kind: "run", graph, status: "running", created_at: "2026-10-15 10:00:00", completed_stages: 3, total_stages: 6, budget: { limit_hours: 2, used_hours: .25, reserved_hours: 1, remaining_hours: .75 }, notifications: { enabled: true }, stages: graph.nodes.map((n, i) => ({ key: n.id, label: catalogue.blocks.find((b) => b.type === n.type).label, job_ids: n.id === "training" ? [job.id] : [], job_id: n.id === "training" ? job.id : undefined, job: n.id === "training" ? job : undefined, status: i < 3 ? "completed" : i === 3 ? "running" : "pending" })) };
  run.stages[3].status = "pending";
  delete run.stages[3].job_id;
  delete run.stages[3].job;
  state.runs.push(run);
  await page.goto("/training?run=workflow-fixture");
  await expect(page.getByRole("checkbox", { name: "Follow active action", exact: true })).toBeChecked();
  Object.assign(run.stages[3], { status: "queued", job_id: job.id, job });
  await expect(page.getByRole("heading", { name: "Current action", exact: true })).toBeVisible({ timeout: 10000 });
  await expect(page.getByText("Worker connection: connected · Execution: running", { exact: true })).toBeVisible();
  await expect(page.locator(".wf-live-details").getByRole("heading", { name: "Training loss", exact: true })).toBeVisible();
  await expect(page.locator(".wf-live-details").getByRole("heading", { name: "Evaluation loss", exact: true })).toBeVisible();

  await screenshot(page, testInfo, "workflow-active");
  job.status = "failed"; job.phase = "publishing"; job.result = { compute_status: "completed", storage_publication: { node_name: "store01", status: "failed" }, elapsed_seconds: 900, gpu_count: 1 };
  run.status = "failed"; run.stages[3].status = "failed"; run.stages[3].error_message = "Compute finished. File publication needs retry.";
  await expect(page.getByRole("button", { name: "Retry file transfer", exact: true })).toBeVisible({ timeout: 10000 });
  await screenshot(page, testInfo, "workflow-recovery");
  await page.getByRole("button", { name: "Retry file transfer", exact: true }).click(); expect(state.recoveries.at(-1)).toEqual({ action: "retry_transfer" });
  const inspector = page.getByRole("complementary", { name: "Selected action" });
  await inspector.getByLabel("Time limit · minutes", { exact: true }).fill("15");
  await page.getByLabel("Run budget for the next attempt", { exact: false }).fill("3");
  expect(graph.nodes.find(node => node.id === "training").settings.max_minutes).toBe(60);
  expect(job.training_config.max_runtime_seconds).toBe(3600);
  await expect(page.getByLabel("Run name", { exact: true })).toBeDisabled();
  await page.getByRole("checkbox", { name: "Use this runtime for remaining actions", exact: true }).check();
  await screenshot(page, testInfo, "workflow-recovery-adjusted");
  await page.getByRole("button", { name: "Start a new attempt", exact: true }).click();
  expect(state.recoveries.at(-1)).toEqual({ action: "new_attempt", use_current_runtime: true, update_pending_runtime: true, settings: { max_minutes: 15 }, gpu_budget_hours: 3 });
  job.status = "completed"; job.phase = "completed"; job.result.storage_publication.status = "verified"; run.status = "completed"; run.completed_stages = 6;
  run.budget = { limit_hours: 2, used_hours: .25, reserved_hours: 0, remaining_hours: 1.75 };
  run.stages.forEach((s) => { s.status = "completed"; delete s.error_message; });
  run.stages[4].result = { node_name: "buildhost", split: "test", evaluation: { languages: { en: { wer: .12, cer: .05, latency_p50_seconds: .04 } } } };
  run.stages[5].result = { library_run_id: run.id, library_name: "Selected speech model", model_path: "/models/selected/asr", storage_publication: { node_name: "store01", status: "verified" } };
  await expect(page.getByRole("heading", { name: "Experiment results", exact: true })).toBeVisible({ timeout: 10000 });
  await expect(page.getByRole("link", { name: "Open Model Library", exact: true })).toBeVisible();
  await expect(page.getByRole("table")).toContainText("12.00%");
  await expect(page.getByText("Worker connection: connected · Execution: completed", { exact: true })).toBeVisible({ timeout: 10000 });
  for (const width of [810, 768, 1024, 810]) {
    await page.setViewportSize({ width, height: 1080 });
    await page.evaluate(() => new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve))));
  }
  await screenshot(page, testInfo, "workflow-results"); expect(state.errors).toEqual([]);
});

test("run graph grows around long labels, ports and progress without pale surfaces", async ({ page }, testInfo) => {
  const state=await fixture(page);
  const kinds=["model","train","publish"];
  const graph={nodes:kinds.map((type,index)=>({id:type,type,position:{x:index*400,y:0},settings:{},label:`${catalogue.blocks.find(block=>block.type===type).label} · multilingual speech experiment with a long operator-defined action name and checkpoint reference`})),edges:[]};
  const job={id:"long-phase",status:"running",phase:"Encoding and validating multilingual audio features before the next checkpoint publication",latest_metrics:{step:123456}};
  state.runs.push({id:"long-run",kind:"run",output_name:"Long-label experiment",graph,status:"running",budget:{limit_hours:4},stages:graph.nodes.map(node=>({key:node.id,label:node.label,status:"running",job}))});
  await page.goto("/training?run=long-run");
  await page.getByRole("button",{name:"Graph",exact:true}).click();
  await expect(page.locator(".wf-node")).toHaveCount(3);
  await page.getByRole("button",{name:"Expand editor",exact:true}).click();
  await expect.poll(()=>page.locator(".wf-node").evaluateAll(nodes=>nodes.flatMap((node,index)=>{
    const box=node.getBoundingClientRect();
    const parts=[...node.children].filter(el=>!el.classList.contains("react-flow__handle"));
    const problems=[];
    parts.forEach((el,i)=>{
      const rect=el.getBoundingClientRect();
      if(rect.bottom>box.bottom+1||rect.right>box.right+1)problems.push(`node ${index}: text outside block`);
      if(i&&rect.top<parts[i-1].getBoundingClientRect().bottom-1)problems.push(`node ${index}: text overlap`);
    });
    const style=getComputedStyle(node);
    const rgb=style.backgroundColor.match(/[\d.]+/g)?.slice(0,3).map(Number)||[255,255,255];
    if(style.backgroundImage!=="none"||Math.max(...rgb)>90)problems.push(`node ${index}: pale background`);
    return problems;
  }))).toEqual([]);
  await page.locator(".wf-editor").scrollIntoViewIfNeeded();
  await screenshot(page,testInfo,"workflow-long-labels");
  expect(state.errors).toEqual([]);
});


test("arrange uses measured heights for parallel training blocks", async ({ page }, testInfo) => {
  await fixture(page);
  await page.goto("/training");
  await page.getByRole("button",{name:"New run",exact:true}).click();
  await page.getByRole("button",{name:"Create speech workflow"}).click();
  await page.getByRole("button",{name:"Steps",exact:true}).click();
  await page.locator(".wf-step").filter({hasText:"Train model"}).click();
  await page.getByLabel("Action name",{exact:true}).fill("Training pass with a long multilingual experiment name and retained checkpoint reference ".repeat(3));
  await page.getByRole("button",{name:"Duplicate action",exact:true}).click();
  await page.getByRole("button",{name:"Graph",exact:true}).click();
  await expect(page.locator(".wf-node")).toHaveCount(7);
  await expect.poll(()=>page.locator(".wf-node").evaluateAll(nodes=>nodes.every(node=>node.getBoundingClientRect().height>0))).toBe(true);
  await page.getByRole("button",{name:"Arrange",exact:true}).click();
  await expect.poll(()=>page.locator(".react-flow__node").evaluateAll(nodes=>nodes.flatMap((node,index)=>{
    const a=node.getBoundingClientRect();
    return nodes.slice(index+1).filter(other=>{const b=other.getBoundingClientRect();return Math.min(a.right,b.right)>Math.max(a.left,b.left)+1&&Math.min(a.bottom,b.bottom)>Math.max(a.top,b.top)+1;}).map(()=>"blocks overlap");
  }))).toEqual([]);
  await screenshot(page,testInfo,"workflow-arranged");
});


test("operator selects storage versions and continues a reader without entering paths", async ({ page }, testInfo) => {
  const { drafts, errors } = await fixture(page);
  await page.goto("/training");
  await page.getByRole("button", { name: "New run", exact: true }).click();
  await page.getByRole("button", { name: "Create speech workflow" }).click();
  await page.getByLabel("Run budget · GPU-hours", { exact: true }).fill("24");
  await page.getByLabel("Responsible user", { exact: true }).fill("operator");
  await page.getByLabel("Model", { exact: true }).selectOption("reader:previous");
  await expect(page.getByLabel("Model directory", { exact: true })).toHaveJSProperty("readOnly", true);

  await page.getByRole("button", { name: "Steps", exact: true }).click();
  await page.locator(".wf-step").filter({ hasText: "Dataset version" }).click();
  await expect(page.getByLabel("Prepared dataset", { exact: true }).locator("option").last()).toHaveText(/store01 · english-v1/);
  await page.getByLabel("Prepared dataset", { exact: true }).selectOption("prepared-version");
  await screenshot(page, testInfo, "storage-dataset-selection");
  await page.locator(".wf-step").filter({ hasText: "Train model" }).click();
  await page.getByRole("button", { name: "Use previous training settings" }).click();
  await expect(page.locator(".wf-inspector").getByLabel("Learning rate", { exact: true })).toHaveValue("0.00003");
  await expect(page.getByText(/Reusing 2 feature caches/)).toBeVisible();
  await page.getByRole("button", { name: "Save draft", exact: true }).click();
  const model = drafts[0].graph.nodes.find(node => node.id === "model");
  const training = drafts[0].graph.nodes.find(node => node.id === "training");
  expect(model.settings.source_job_id).toBe("previous");
  expect(training.settings.decoder).toBe("word_embeddings");
  expect(training.settings.method).toBe("ctc_head");
  await page.locator(".wf-inspector").getByText("Additional settings", { exact: true }).click();
  await expect(page.locator(".wf-inspector").getByLabel("Speech decoder", { exact: true })).toHaveValue("word_embeddings");

  expect(training.advanced.feature_cache_paths).toEqual(["/cache/libri", "/cache/fleurs"]);
  expect(training.advanced).not.toHaveProperty("gpu_budget_hours");
  expect(training.advanced).not.toHaveProperty("dataset_root");
  expect(drafts[0].operator_username).toBe("operator");
  expect(drafts[0].gpu_budget_hours).toBe(24);
  await page.locator(".wf-step").filter({ hasText: "Evaluate model" }).click();
  await page.getByLabel("Evaluation split", { exact: true }).selectOption("accented-test");
  await page.getByRole("button", { name: "Save draft", exact: true }).click();
  expect(drafts[0].graph.nodes.find(node => node.id === "evaluation").settings.split).toBe("accented-test");
  await page.locator(".wf-inspector").getByRole("button", { name: "Duplicate action", exact: true }).click();
  await page.getByLabel("Action name", { exact: true }).fill("Additional held-out test");
  await page.getByLabel("Start after · optional", { exact: true }).selectOption("evaluation");
  await page.locator(".wf-step").filter({ hasText: "Save model" }).click();
  const checkOutput = page.getByLabel("Final check · optional", { exact: true });
  const additionalOutput = await checkOutput.locator("option").filter({hasText:"Additional held-out test ·"}).getAttribute("value");
  await checkOutput.selectOption(additionalOutput);
  const steps = await page.locator(".wf-step strong").allTextContents();
  expect(steps.indexOf("Additional held-out test")).toBeLessThan(steps.indexOf("Save model"));


  await screenshot(page, testInfo, "continued-reader-settings");
  expect(errors).toEqual([]);
});


test("ordinary user can read history but cannot use Training mutation controls", async ({ page }) => {
  await fixture(page, "user");
  await page.goto("/training");
  await expect(page.getByRole("button", { name: "New run", exact: true })).toBeDisabled();
  await expect(page.getByText(/Training history is read-only/)).toBeVisible();
  await expect(page.getByRole("button", { name: "Job setup", exact: true })).toHaveCount(0);
  await expect(page.getByRole("button", { name: "History", exact: true })).toBeEnabled();
});


for (const [owner, controls] of [[7, true], [8, false]]) {
  test(`a Training operator ${controls ? "changes an own run" : "cannot change the run of another operator"}`, async ({ page }) => {
    const state = await fixture(page, "training_operator");
    const graph = { nodes: [{ id: "work", type: "train", label: "Train a model", position: { x: 0, y: 0 }, settings: { node_name: "buildhost", gpu_ids: ["0"], max_minutes: 30 } }], edges: [] };
    const run = { kind: "run", owner_user_id: owner, created_at: "2026-10-15 10:00:00", budget: { limit_hours: 2 }, completed_stages: 0, total_stages: 1 };
    state.runs.push({ ...run, id: "graph-run", output_name: "Owned graph", status: "running", storage_node: "store01", graph,
      stages: [{ key: "work", label: "Train a model", status: "running", job_ids: [] }] });
    await page.goto("/training?run=graph-run");
    const workflow = page.getByRole("region", { name: "Training workflow", exact: true });
    const notice = page.getByText("Only the owner of this run or an administrator can change it.", { exact: true });
    await expect(workflow.getByRole("button", { name: "Stop and save", exact: true })).toBeEnabled({ enabled: controls });
    await expect(workflow.getByRole("checkbox", { name: /Email run events/ })).toBeEnabled({ enabled: controls });
    await expect(page.getByRole("button", { name: "New run", exact: true })).toBeEnabled();
    await expect(notice).toHaveCount(controls ? 0 : 1);

    state.runs[0] = { ...run, id: "stage-run", output_name: "Owned stages", status: "running", has_active_stages: false, phase: "Check",
      stages: [{ key: "check", label: "Check", status: "running", manual: true, job_ids: [] }] };
    await page.goto("/training?run=stage-run");
    await expect(page.getByRole("region", { name: "Training cycle", exact: true }).getByRole("button", { name: "Stop and save", exact: true })).toBeEnabled({ enabled: controls });
    await expect(notice).toHaveCount(controls ? 0 : 1);

    const job = { id: "single-job", output_name: "Single job", method: "dataset_prepare", status: "completed", owner_user_id: owner, created_at: "2026-10-15 10:00:00" };
    state.executionJobs.push(job); state.runs[0] = { ...job, kind: "job" };
    await page.goto("/training");
    await page.locator(".training-run-open").filter({ hasText: "Single job" }).click();
    for (const name of ["Hide", "Delete"])
      await expect(page.getByRole("button", { name, exact: true })).toBeEnabled({ enabled: controls });
    expect(state.errors).toEqual([]);
  });
}

test("Training settings show source credentials only to users who can change training", async ({ page }) => {
  const requests = [];
  page.on("request", request => { if (request.url().endsWith("/training/credentials")) requests.push(request.url()); });
  await fixture(page, "user");
  await page.goto("/settings/training");
  await expect(page.getByRole("heading", { name: "Executors and access", exact: true })).toBeVisible();
  await expect(page.getByRole("region", { name: "Training source credentials", exact: true })).toHaveCount(0);
  expect(requests).toEqual([]);
});

test("diagnostic parameters and dependencies remain valid across action selection", async ({ page }) => {
  const { drafts, errors } = await fixture(page);
  await page.goto("/training");
  await page.getByRole("button", { name: "New run", exact: true }).click();
  await page.getByRole("button", { name: "Create speech workflow" }).click();
  await page.getByRole("button", { name: "Steps", exact: true }).click();
  await page.locator(".wf-step").filter({ hasText: "Train model" }).click();
  await page.getByLabel("Start after · optional", { exact: true }).selectOption("model");
  await page.getByLabel("Training source shares", { exact: true }).fill("libri=.5, ami=");
  await page.getByLabel("Action name", { exact: true }).click();
  await expect(page.getByLabel("Training source shares", { exact: true })).toHaveAttribute("aria-invalid", "true");
  await page.locator(".wf-step").filter({ hasText: "Dataset version" }).click();
  await page.getByRole("button", { name: "Check plan", exact: true }).click();
  await expect(page.getByLabel("Training source shares", { exact: true })).toHaveValue("libri=.5, ami=");
  await page.getByLabel("Training source shares", { exact: true }).fill("libri=1, ami=0");
  await page.getByRole("button", { name: "Save draft", exact: true }).click();
  await expect.poll(() => drafts[0].graph.nodes.find(node => node.id === "training").settings.source_sampling_weights).toEqual({ libri: 1, ami: 0 });
  expect(drafts[0].graph.edges.some(edge => edge.target === "training" && edge.targetHandle === "after" && edge.source === "model")).toBe(true);
  await page.getByRole("button", { name: "Add action", exact: true }).click();
  await page.getByLabel("Find an action", { exact: true }).fill("Build feature cache");
  await page.locator(".wf-catalog-action").filter({ hasText: "Build feature cache" }).click();
  await page.getByLabel("Speech decoder", { exact: true }).selectOption("word_embeddings");
  await expect(page.getByLabel("Speech decoder", { exact: true })).toHaveValue("word_embeddings");
  if (page.viewportSize().width <= 800) {
    await page.getByRole("button", { name: "Back to actions", exact: true }).click();
    await expect(page.locator(".wf-step.is-selected")).toBeInViewport();
    await page.locator(".wf-step").filter({ hasText: "Train model" }).click();
    await expect(page.locator(".wf-inspector h4")).toBeInViewport();
  }
  expect(errors).toEqual([]);
});


test("saved checkpoint selection and deferred quality checks survive draft save", async ({ page }, testInfo) => {
  const state = await fixture(page);
  await page.goto("/training");
  await page.getByRole("button", { name: "New run", exact: true }).click();
  await page.getByRole("button", { name: "Create speech workflow" }).click();
  await page.getByRole("button", { name: "Steps", exact: true }).click();
  await page.getByRole("button", { name: "Add action", exact: true }).click();
  await page.getByRole("button", { name: /Restore speech checkpoint Prepare a saved/ }).click();
  await page.getByLabel("Training action", { exact: true }).selectOption("bounded-source");
  await expect(page.getByLabel("Execution node", { exact: true })).toHaveValue("buildhost");
  await page.getByLabel("Saved step", { exact: true }).selectOption("200");
  await page.getByRole("button", { name: "Explain Saved step", exact: true }).click();
  await expect(page.getByRole("dialog", { name: "Saved step explanation", exact: true })).toContainText("calibration");
  await page.keyboard.press("Escape");
  await screenshot(page, testInfo, "workflow-checkpoint-source");
  await page.locator(".wf-step").filter({ hasText: "Train model" }).click();
  await page.getByLabel("Checkpoint selection", { exact: true }).selectOption("post_calibration");
  await page.getByRole("button", { name: "Save draft", exact: true }).click();
  await expect(page.getByRole("status").filter({ hasText: /^Saved$/ })).toBeVisible();
  expect(state.drafts[0].graph.nodes.find(node => node.type === "checkpoint").settings.checkpoint_step).toBe(200);
  expect(state.drafts[0].graph.nodes.find(node => node.type === "train").settings.checkpoint_selection).toBe("post_calibration");
  expect(state.errors).toEqual([]);
});


test("quality conditions accept measured models and reports but exclude datasets", async ({ page }, testInfo) => {
  const state = await fixture(page);
  await page.goto("/training");
  await page.getByRole("button", { name: "New run", exact: true }).click();
  await page.getByRole("button", { name: "Create speech workflow" }).click();
  await page.getByRole("button", { name: "Steps", exact: true }).click();
  await page.getByRole("button", { name: "Add action", exact: true }).click();
  await page.getByRole("button", { name: /Keep better speech reader Keep the eligible/ }).click();
  await page.getByRole("button", { name: "Save draft", exact: true }).click();
  await expect.poll(() => state.drafts[0].graph.nodes.some(node => node.type === "select_model")).toBe(true);
  const selected = state.drafts[0].graph.nodes.find(node => node.type === "select_model");
  await page.getByRole("button", { name: "Add action", exact: true }).click();
  await page.getByRole("button", { name: /Check quality goal Check a declared/ }).click();
  const report = page.getByLabel("Measured result", { exact: true });
  await expect(report.locator(`option[value="${selected.id}"]`)).toHaveCount(1);
  const dataset = state.drafts[0].graph.nodes.find(node => node.type === "dataset");
  const evaluation = state.drafts[0].graph.nodes.find(node => node.type === "evaluate");
  await expect(report.locator(`option[value="${dataset.id}"]`)).toHaveCount(0);
  await expect(report.locator(`option[value="${evaluation.id}"]`)).toHaveCount(1);
  await report.selectOption(selected.id);
  await page.getByLabel("Metric", { exact: true }).fill("goal.actual");
  await page.getByLabel("Comparison", { exact: true }).selectOption("gte");
  await page.getByLabel("Target value", { exact: true }).fill("20");
  await page.getByRole("button", { name: "Explain Measured result connection", exact: true }).click();
  await expect(page.getByRole("dialog", { name: "Measured result connection explanation", exact: true })).toContainText("measured model");
  await screenshot(page, testInfo, "workflow-model-quality-condition");
  await page.keyboard.press("Escape");
  await page.getByRole("button", { name: "Save draft", exact: true }).click();
  await expect.poll(() => state.drafts[0].graph.nodes.some(node => node.type === "condition" && node.settings.target === 20)).toBe(true);
  const condition = state.drafts[0].graph.nodes.find(node => node.type === "condition");
  expect(state.drafts[0].graph.edges).toContainEqual(expect.objectContaining({ source: selected.id, target: condition.id, targetHandle: "report" }));
  expect(condition.settings).toMatchObject({ metric: "goal.actual", operator: "gte", target: 20 });
  expect(state.errors).toEqual([]);
});

test("registered executor fields retain focus and expose named outputs", async ({ page }, testInfo) => {
  const schema = { type: "object", required: ["sample_limit"], additionalProperties: false, properties: {
    sample_limit: { type: "integer", title: "Sample limit", description: "Maximum input rows retained for this prepared version.", minimum: 1, default: 100 },
    shuffle: { type: "boolean", title: "Shuffle samples", description: "Use a reproducible shuffled input order.", default: true },
  } };
  const operation = { type: "runtime.example.prepare", version: 1, label: "Prepare indexed samples", description: "Create a checked dataset using a registered executor.", inputs: [], output: "dataset",
    outputs: [{ key: "data", type: "dataset", label: "Prepared samples" }, { key: "quality", type: "report", label: "Input checks" }],
    fields: [{ key: "node_name", type: "node", label: "Execution node", default: "buildhost", help: "The node that prepares these samples." },
      { key: "parameters", type: "schema", label: "Operation settings", default: {}, schema, help: "Preparation limits and sampling." }] };
  const state = await fixture(page, "admin", [operation]);
  await page.goto("/training");
  await page.getByRole("button", { name: "New run", exact: true }).click();
  await page.getByRole("button", { name: "Create speech workflow", exact: true }).click();
  await page.getByRole("button", { name: "Add action", exact: true }).click();
  await page.getByRole("button", { name: /Prepare indexed samples/ }).click();
  const limit = page.getByRole("spinbutton", { name: /Sample limit/ });
  await expect(limit).toHaveValue("100");
  await limit.fill("");
  await limit.pressSequentially("2500");
  await expect(limit).toHaveValue("2500");
  await expect(limit).toBeFocused();
  const help = page.getByRole("button", { name: "Explain Sample limit", exact: true });
  await help.click();
  await expect(page.getByRole("dialog", { name: "Sample limit explanation", exact: true })).toContainText("Maximum input rows");
  await page.keyboard.press("Escape");
  await page.getByRole("checkbox", { name: "Shuffle samples" }).uncheck();
  await page.getByRole("button", { name: "Save draft", exact: true }).click();
  const added = state.drafts[0].graph.nodes.find(node => node.type === operation.type);
  expect(added.settings.parameters).toEqual({ sample_limit: 2500, shuffle: false });
  expect(added.id).toMatch(/^[a-z0-9-]+$/);
  await screenshot(page, testInfo, "executor-form");
  await page.getByRole("button", { name: "Graph", exact: true }).click();
  const output = page.locator(`.react-flow__node[data-id="${added.id}"]`);
  await expect(output.locator('.react-flow__handle[data-handleid="data"]')).toHaveCount(1);
  await expect(output.locator('.react-flow__handle[data-handleid="quality"]')).toHaveCount(1);
  await screenshot(page, testInfo, "executor-parameters");
  const violations = await page.evaluate(async () => (await window.axe.run()).violations.filter(v => ["serious", "critical"].includes(v.impact)));
  expect(violations).toEqual([]);
  expect(state.errors).toEqual([]);
});


test("CUDA action node choices keep storage available for file actions", async ({page}, testInfo) => {
  const state = await fixture(page);
  await page.route("**/api/v1/hostd/hosts**", route => route.fulfill({contentType:"application/json",body:JSON.stringify({items:[{node_name:"buildhost",session_state:"connected"},{node_name:"store01",session_state:"connected"}]})}));
  let gpuNodes=["buildhost"];
  await page.route("**/api/v1/training/resources", route => route.fulfill({contentType:"application/json",body:JSON.stringify({storage_nodes:[{node_name:"store01",connected:true}],gpu_nodes:gpuNodes})}));
  await page.goto("/training");
  await page.getByRole("button",{name:"New run",exact:true}).click();
  await page.getByRole("button",{name:"Create speech workflow",exact:true}).click();
  await page.getByRole("button",{name:"Steps",exact:true}).click();
  const editor=page.getByRole("region",{name:"Training workflow",exact:true});
  await editor.locator(".wf-step").filter({hasText:"Prepare inputs"}).click();
  await expect(editor.getByRole("combobox",{name:/Execution node/})).toContainText("store01");
  if(await editor.getByRole("button",{name:"Back to actions",exact:true}).isVisible()) await editor.getByRole("button",{name:"Back to actions",exact:true}).click();
  await editor.locator(".wf-step").filter({hasText:"Train model"}).click();
  const compute=editor.getByRole("combobox",{name:/Execution node/});
  await expect(compute).not.toContainText("store01");
  await compute.selectOption("buildhost");
  await page.getByRole("button",{name:"Save draft",exact:true}).click();
  gpuNodes=[];
  await page.clock.install();
  await page.reload();
  await page.getByRole("button",{name:"New run",exact:true}).click();
  await page.getByLabel("Open a saved draft",{exact:true}).selectOption(state.drafts[0].id);
  await page.getByRole("button",{name:"Steps",exact:true}).click();
  if(await editor.getByRole("button",{name:"Back to actions",exact:true}).isVisible()) await editor.getByRole("button",{name:"Back to actions",exact:true}).click();
  await editor.locator(".wf-step").filter({hasText:"Train model"}).click();
  await expect(compute).toHaveValue("buildhost");
  await expect(compute.locator('option[value="buildhost"]')).toBeDisabled();
  await expect(editor.getByText("No registered node reports CUDA GPUs. Check its connection and GPU telemetry.")).toBeVisible();
  await compute.scrollIntoViewIfNeeded();
  await screenshot(page,testInfo,"cuda-node-unavailable");
  gpuNodes=["buildhost"];
  await page.clock.runFor(15000);
  await expect(compute.locator('option[value="buildhost"]')).toBeEnabled();
  expect(state.errors).toEqual([]);
});
test("operators generate an editable plan with registered storage resources", async ({ page }, testInfo) => {
  const operation = { type:"runtime.example.train", label:"Train a model", description:"Use the selected data.", inputs:[], outputs:[{ key:"model", type:"model", label:"Model" }], fields:[{ key:"parameters", type:"schema", label:"Settings", default:{}, schema:{ type:"object", properties:{} }, help:"Training settings." }] };
  await fixture(page, "training_operator", [operation]);
  await page.route("**/api/v1/hostd/hosts**", route => route.fulfill({ contentType:"application/json", body:JSON.stringify({ items:[{node_name:"buildhost",session_state:"connected"},{node_name:"store01",session_state:"connected"},{node_name:"no-telemetry",session_state:"connected",capacity_summary:{gpu_count:2}}] }) }));
  const schema = { type:"object", additionalProperties:false, required:["dataset","node"], "x-naim-order":["dataset","node","row_limits","search_space"], properties:{
    row_limits:{type:"object",title:"Source split sample limits",description:"Keep independent source partitions when taking a sample.","x-naim-order":["train","validation","test"],properties:{
      test:{type:"integer",title:"Test row limit"},train:{type:"integer",title:"Training row limit"},validation:{type:"integer",title:"Development row limit"}}},
    node:{type:"string",title:"Compute node",description:"Use a node that reports CUDA GPUs.",format:"naim:cuda-node"},
    search_space:{ type:"object", title:"Search ranges", description:"The bounded parameter suggestions.", default:{ learning_rate:{ low:0.000001, high:0.00005, log:true } }, additionalProperties:{ type:"object", title:"Range", properties:{
      low:{ type:"number", title:"Minimum", description:"The smallest allowed value." }, high:{ type:"number", title:"Maximum", description:"The largest allowed value." },
      log:{ type:"boolean", title:"Logarithmic", description:"Sample orders of magnitude.", default:false } } } },
    dataset:{ type:"string", title:"Input dataset", description:"Select checked data from a registered storage node.", "x-naim-resource": { collection:"artifacts", match:{ kind:"dataset", format:"naim-records-v1" } } } } };
  await page.route("**/api/v1/training/resources", route => route.fulfill({ contentType:"application/json", body:JSON.stringify({ storage_nodes:[{ node_name:"store01", connected:true }], gpu_nodes:["buildhost"], artifacts:[
    { id:"saved:data:dataset", name:"Speech data · checked version", node_name:"buildhost", storage_node:"store01", kind:"dataset", format:"naim-records-v1" },
    { id:"wrong:model", name:"Wrong model", kind:"model", format:"naim-records-v1" },
    { id:"wrong:format", name:"Wrong format", kind:"dataset", format:"unprepared" },
  ] }) }));
  let submitted;
  await page.route("**/api/v1/training/plans**", route => {
    if (route.request().method() === "GET") return route.fulfill({ contentType:"application/json", body:JSON.stringify({ plans:[{ id:"example.prepare", label:"Prepare data", parameters:{ type:"object", properties:{}, additionalProperties:false } }, { id:"example.speech", label:"Speech recognition", description:"Train and check a speech model.", parameters:schema }] }) });
    submitted = route.request().postDataJSON();
    return route.fulfill({ status:201, contentType:"application/json", body:JSON.stringify({ draft:{ id:"generated-plan", revision:1, ...submitted, graph:{ nodes:[{ id:"training", type:operation.type, position:{ x:0,y:0 }, settings:{ parameters:{} } }], edges:[] } } }) });
  });
  await page.goto("/training");
  await page.getByRole("button", { name:"New run", exact:true }).click();
  await page.getByLabel("Workflow template", { exact:true }).selectOption("example.speech");
  await expect(page.getByRole("combobox", { name:/^Input dataset/ })).toHaveValue("");
  await expect(page.getByRole("combobox", { name:/^Compute node/ })).toHaveValue("");
  await screenshot(page, testInfo, "generated-plan-unselected-inputs");
  await page.getByLabel("Experiment name", { exact:true }).fill("My checked speech model");
  await page.getByLabel("Output storage", { exact:true }).selectOption("store01");
  await page.getByRole("combobox", { name:/^Input dataset/ }).selectOption({ label:"Speech data · checked version · store01" });
  await expect(page.getByRole("combobox", { name:/^Input dataset/ })).not.toContainText("Wrong");
  const compute = page.getByRole("combobox", {name:/^Compute node/});
  await expect(compute).toContainText("buildhost");
  await expect(compute).not.toContainText("store01");
  await expect(compute).not.toContainText("no-telemetry");
  await compute.selectOption({label:"buildhost"});
  const limits = page.locator('fieldset[id$="_row_limits"]');
  await expect(limits.locator("label")).toHaveText(["Training row limit", "Development row limit", "Test row limit"]);
  await expect(limits.getByText("Keep independent source partitions when taking a sample.",{exact:true})).not.toBeVisible();
  await limits.getByRole("button",{name:"Explain Source split sample limits",exact:true}).click();
  await expect(page.getByRole("dialog").getByText("Keep independent source partitions when taking a sample.",{exact:true})).toBeVisible();
  await page.getByRole("dialog").getByRole("button",{name:"Close explanation",exact:true}).click();
  await page.getByRole("spinbutton",{name:"Training row limit",exact:true}).fill("16");
  const minimum = page.getByRole("spinbutton", { name:"Minimum", exact:true });
  await expect(minimum).toHaveValue("0.000001");
  await expect(page.getByRole("checkbox", { name:"Logarithmic", exact:true })).toBeChecked();
  await minimum.fill("0.0000005");
  await expect(minimum).toBeFocused();
  await expect(page.getByRole("textbox", { name:"Field name", exact:true })).toHaveValue("learning_rate");
  const labels = await page.locator('.wf-schema-form > .form-group > .wf-field > fieldset > .form-group > .wf-field > .wf-field-title > label').allTextContents();
  expect(labels[0]).toContain("Input dataset");
  await expect(page.getByRole("button", { name:"Add", exact:true }).locator("svg")).toHaveCount(1);
  const violations = await page.evaluate(async () => (await window.axe.run()).violations.filter(v => ["serious", "critical"].includes(v.impact)));
  expect(violations).toEqual([]);
  await screenshot(page, testInfo, "generated-plan-inputs");
  await page.getByRole("button", { name:"Create editable plan", exact:true }).click();
  await expect(page.getByLabel("Run name", { exact:true })).toHaveValue("My checked speech model");
  expect(submitted.parameters.node).toBe("buildhost");
  expect(submitted.parameters.dataset).toBe("saved:data:dataset");
  expect(submitted.storage_node).toBe("store01");
  expect(submitted.parameters.search_space.learning_rate).toEqual({ low:0.0000005, high:0.00005, log:true });
  await expect(page.getByRole("button", { name:"Start workflow", exact:true })).toBeVisible();
  await screenshot(page, testInfo, "generated-plan-review");
});

test("a named package import keeps its zero GPU budget", async ({ page }, testInfo) => {
  const operation = {type:"runtime.example.restore_package",label:"Import a saved package",description:"Restore checked files on storage.",inputs:[],outputs:[{key:"output",type:"artifact",label:"Imported version"}],fields:[]};
  const state = await fixture(page,"training_operator",[operation]);
  const previous = {nodes:[{id:"model",type:"model",position:{x:0,y:0},settings:{model_id:"base",model_path:"/models/base"}}],edges:[]};
  state.runs.push({id:"previous-import",kind:"run",output_name:"Previous model result",status:"completed",completed_stages:1,total_stages:1,graph:previous,budget:{limit_hours:0},operator:{username:"operator"},stages:[{key:"model",status:"completed",result:{complete:true}}]});
  await page.route("**/api/v1/training/resources", route => route.fulfill({contentType:"application/json",body:JSON.stringify({storage_nodes:[{node_name:"store01",connected:true}],packages:[{id:"native:reader",name:"Selected speech reader",kind:"model",node_name:"store01"}]})}));
  let submitted;
  await page.route("**/api/v1/training/plans**", route => {
    if(route.request().method()==="GET") return route.fulfill({contentType:"application/json",body:JSON.stringify({plans:[{id:"example.import",label:"Import a saved training package",budget_hint_hours:0,parameters:{type:"object",properties:{package:{type:"string",title:"Saved package",description:"Choose a published package by name.","x-naim-resource":{collection:"packages"}}},required:["package"]}}]})});
    submitted=route.request().postDataJSON();
    return route.fulfill({status:201,contentType:"application/json",body:JSON.stringify({draft:{id:"import-plan",revision:1,...submitted,graph:{nodes:[{id:"restore",type:operation.type,position:{x:0,y:0},settings:{}}],edges:[]}}})});
  });
  let releaseSnapshot;
  const snapshotReady=new Promise(resolve=>{releaseSnapshot=resolve;});
  await page.route("**/api/v1/training/runs/previous-import/snapshot",async route=>{
    await snapshotReady;
    await route.fallback();
  });
  const requested=page.waitForRequest("**/api/v1/training/runs/previous-import/snapshot");
  await page.goto("/training?run=previous-import");
  await requested;
  await expect(page.getByRole("status").filter({hasText:"Loading selected run…"})).toBeVisible();
  await screenshot(page,testInfo,"saved-run-loading");
  await page.getByRole("button",{name:"New run",exact:true}).click();
  await expect(page.getByLabel("Run GPU-hours",{exact:true})).toHaveValue("0");
  releaseSnapshot();
  await page.getByLabel("Experiment name",{exact:true}).fill("Reuse my selected reader");
  await page.getByRole("region", { name:"Generate training plan" }).getByLabel("Output storage",{exact:true}).selectOption("store01");
  await page.getByRole("combobox",{name:/^Saved package/}).selectOption({label:"Selected speech reader · store01"});
  await screenshot(page,testInfo,"package-import");
  await page.getByRole("button",{name:"Create editable plan",exact:true}).click();
  expect(submitted.gpu_budget_hours).toBe(0);
  expect(submitted.parameters.package).toBe("native:reader");
  await expect(page.getByRole("spinbutton",{name:"Run budget · GPU-hours",exact:true})).toHaveValue("0");
  await page.getByRole("textbox",{name:"Responsible user",exact:true}).fill("operator");
  const duplicates = await page.locator(".wf-workspace [id]").evaluateAll(elements => {
    const ids=elements.map(element=>element.id);return ids.filter((id,index)=>ids.indexOf(id)!==index);
  });
  expect(duplicates).toEqual([]);
  await expect(page.getByRole("textbox",{name:"Run name",exact:true})).toHaveValue("Reuse my selected reader");
});

test("advanced executor fields retain values and reveal invalid saved settings", async ({ page }, testInfo) => {
  const schema = { type:"object", title:"Training parameters", additionalProperties:false, "x-naim-primary":["batch_size"], properties:{
    batch_size:{type:"integer",title:"Batch size",description:"Records processed in each update.",minimum:1,default:4},
    seed:{type:"integer",title:"Random seed",description:"Repeat the initial random state.",minimum:0,default:42},
  } };
  const operation = {type:"runtime.example.grouped",label:"Train with grouped settings",description:"Review declared parameters.",inputs:[],outputs:[{key:"model",type:"model",label:"Model"}],fields:[
    {key:"parameters",type:"schema",label:"Training parameters",schema,default:{},help:"Framework settings."},
  ]};
  const state = await fixture(page,"training_operator",[operation]);
  state.drafts.push({id:"grouped-settings",revision:1,output_name:"Grouped training settings",gpu_budget_hours:1,
    graph:{nodes:[{id:"train",type:operation.type,position:{x:0,y:0},settings:{parameters:{batch_size:4,seed:-1}}}],edges:[]}});
  await page.goto("/training");
  await page.getByRole("button",{name:"New run",exact:true}).click();
  await page.getByLabel("Open a saved draft",{exact:true}).selectOption("grouped-settings");
  await page.getByRole("button",{name:"Steps",exact:true}).click();
  await page.getByRole("spinbutton",{name:"Batch size",exact:true}).fill("8");
  const disclosure=page.locator("details.wf-schema-advanced");
  await expect(disclosure).toHaveAttribute("open","");
  const seed=page.getByRole("spinbutton",{name:"Random seed",exact:true});
  await expect(seed).toBeVisible();
  await seed.fill("91");
  await expect(seed).toBeFocused();
  await disclosure.locator("summary").click();
  await expect(seed).toBeHidden();
  await screenshot(page,testInfo,"advanced-parameters");
  await disclosure.locator("summary").focus();
  await page.keyboard.press("Enter");
  await expect(seed).toHaveValue("91");
  await page.getByRole("button",{name:"Save draft",exact:true}).click();
  expect(state.drafts[0].graph.nodes[0].settings.parameters).toEqual({batch_size:8,seed:91});
  const violations=await page.evaluate(async()=>(await window.axe.run()).violations.filter(v=>["serious","critical"].includes(v.impact)));
  expect(violations).toEqual([]);
  await screenshot(page,testInfo,"advanced-parameters-open");
  expect(state.errors).toEqual([]);
});

test("completed speech trials show calibrated checkpoint choices", async ({ page }, testInfo) => {
  const state = await fixture(page);
  state.runs.push({ id:"checkpoint-review", kind:"run", output_name:"Calibrated reader comparison", status:"completed", completed_stages:3,total_stages:3,operator:{username:"operator"},
    graph:{ nodes:[{id:"model",type:"model",position:{x:0,y:0},settings:{model_id:"base:encoder",model_path:"/models/base"}},
      {id:"data",type:"dataset",position:{x:0,y:300},settings:{job_id:"prepared-version"}},
      { id:"calibration", type:"calibrate",label:"Trial 1 · Compare calibrated checkpoints", position:{ x:330,y:0 }, settings:{node_name:"buildhost",gpu_ids:["0"],checkpoint_mode:"all_saved"} }],
      edges:[{source:"model",sourceHandle:"output",target:"calibration",targetHandle:"model"},{source:"data",sourceHandle:"output",target:"calibration",targetHandle:"dataset"}] },
    budget:{ limit_hours:8, used_hours:1, reserved_hours:0, remaining_hours:7 }, notifications:{ enabled:true },
    stages:[{key:"model",label:"Initial reader",status:"completed"},{key:"data",label:"Prepared speech data",status:"completed"},
      { key:"calibration", label:"Trial 1 · Compare calibrated checkpoints", status:"completed", result:{
      evaluation:{ hard_wer:.17 }, checkpoint_comparison:{ complete:true,count:3,selected_step:200,candidates:[
        { label:"exported",step:null,hard_wer:.19,eligible:false },{ label:"step-100",step:100,hard_wer:.18,eligible:true },
        { label:"step-200",step:200,hard_wer:.17,eligible:true }] } } }] });
  await page.goto("/training?run=checkpoint-review");
  await page.getByText("Trial 1 · Compare calibrated checkpoints · 3 candidates · selected step 200", { exact:true }).click();
  const table = page.getByRole("table", { name:"Reader candidates after development calibration", exact:true });
  await expect(table).toContainText("17.000%");
  await expect(table).toContainText("Not met");
  await screenshot(page,testInfo,"checkpoint-comparison-results");
  expect(state.errors).toEqual([]);
});

test("administrator can configure a pinned native runtime", async ({ page }, testInfo) => {
  const state = await fixture(page);
  const original = `example.invalid/training@sha256:${"a".repeat(64)}`;
  let image = original;
  await page.route("**/api/v1/training/runtime", route => {
    if (route.request().method() === "PUT") image = route.request().postDataJSON().image;
    return route.fulfill({ contentType: "application/json", body: JSON.stringify({ image, scope: "new_runs_and_explicit_recovery" }) });
  });
  await page.goto("/training");
  await page.getByRole("button", { name: "New run", exact: true }).click();
  await page.getByRole("link", { name: "Training settings", exact: true }).click();
  const section = page.getByRole("region", { name: "Native speech runtime", exact: true });
  await section.getByRole("textbox", { name: "Container with SHA-256 digest", exact: true }).fill(`example.invalid/training@sha256:${"b".repeat(64)}`);
  await section.getByRole("button", { name: "Save runtime", exact: true }).click();
  await expect(section).toContainText("Runtime saved for new runs");
  expect(image).not.toBe(original);
  await screenshot(page, testInfo, "native-runtime-admin");
  expect(state.errors).toEqual([]);
});

async function uploadFixture(page) {
  const common = await fixture(page,"training_operator");
  await page.route("**/api/v1/training/resources",route=>route.fulfill({contentType:"application/json",body:JSON.stringify({storage_nodes:[{node_name:"store01",connected:true}],artifacts:[]})}));
  const parameters={type:"object",properties:{storage:{type:"string",title:"Source storage node",description:"Retain source files here.",format:"naim:storage"},dataset_source_type:{type:"string",title:"Source type",enum:["storage"],default:"storage"},dataset_source:{type:"string",title:"Dataset source",description:"Select retained data."}},required:["storage","dataset_source"],additionalProperties:false};
  await page.route("**/api/v1/training/plans**",route=>route.fulfill({contentType:"application/json",body:JSON.stringify({plans:[{id:"example.storage",label:"Stored dataset",parameters}]})}));
  await page.route("**/api/v1/training/storage/browse**",route=>route.fulfill({status:route.request().method()==="POST"?202:200,contentType:"application/json",body:JSON.stringify(route.request().method()==="POST"?{assignment_id:42}:{status:"applied",listing:{path:"/storage",relative_path:"",entries:[],more:false}})}));
  const state={upload:null,queued:null,bytes:Buffer.alloc(0),confirmations:Infinity,resumes:0,chunks:0};
  const hash=bytes=>createHash("sha256").update(bytes).digest("hex");
  await page.route("**/api/v1/training/uploads**",async route=>{
    const method=route.request().method();const suffix=new URL(route.request().url()).pathname.split("/training/uploads")[1];
    const input=method==="POST"?route.request().postDataJSON():{};
    const reply=data=>route.fulfill({contentType:"application/json",body:JSON.stringify(data)});
    if(!suffix&&method==="GET") return reply({uploads:state.upload?[state.upload]:[]});
    if(!suffix&&method==="POST") {
      state.bytes=Buffer.alloc(0);state.queued=null;
      state.upload={...input,id:"a".repeat(32),status:"uploading",committed_offset:0,prefix_sha256:hash(state.bytes),max_chunk_bytes:16,relative_path:"training/uploads/fixture/data.jsonl"};
      return reply({upload:state.upload});
    }
    if(method==="GET") {
      if(state.queued&&state.confirmations>0&&state.upload.status==="uploading") {
        state.bytes=Buffer.concat([state.bytes,state.queued]);state.queued=null;state.confirmations--;
        state.upload.committed_offset=state.bytes.length;state.upload.prefix_sha256=hash(state.bytes);
      }
      if(state.upload.status==="checking") Object.assign(state.upload,{status:"completed",sha256:hash(state.bytes),source_path:"/storage/training/uploads/fixture/data.jsonl"});
      return reply({upload:state.upload});
    }
    if(suffix.endsWith("/chunk")) {
      const bytes=Buffer.from(input.data_base64,"base64");
      expect(input.offset).toBe(state.bytes.length);expect(input.sha256).toBe(hash(bytes));
      expect(input.prefix_sha256).toBe(hash(Buffer.concat([state.bytes,bytes])));state.queued=bytes;state.chunks++;
    } else if(suffix.endsWith("/pause")) {state.upload.status="paused";state.queued=null;}
    else if(suffix.endsWith("/resume")) {state.upload.status="uploading";state.resumes++;}
    else if(suffix.endsWith("/finish")) {expect(input.sha256).toBe(hash(state.bytes));expect(state.bytes.length).toBe(state.upload.size_bytes);state.upload.status="checking";}
    else if(method==="DELETE") {state.upload.status="cancelled";state.queued=null;}
    else throw new Error("Unexpected upload request "+method+" "+suffix);
    return reply({upload:state.upload});
  });
  await page.goto("/training");
  await page.getByRole("button",{name:"New run",exact:true}).click();
  await page.getByRole("combobox",{name:/^Source storage node/}).selectOption("store01");
  const browse=page.getByRole("button",{name:"Browse source storage",exact:true});
  await browse.click();
  const dialog=page.getByRole("dialog",{name:"Choose a file or dataset folder",exact:true});
  await dialog.getByText("Upload a source file",{exact:true}).click();
  const uploader=dialog.getByRole("region",{name:"Upload source file",exact:true});
  return {...state,live:state,common,browse,dialog,uploader};
}

test("browser upload verifies UTF-8 bytes and selects the saved storage file",async({page},testInfo)=>{
  const state=await uploadFixture(page);const data=Buffer.from('{"text":"Voice data — голос"}\n{"text":"Second record"}\n');
  await state.uploader.locator('input[type="file"]').setInputFiles({name:"data.jsonl",mimeType:"application/json",buffer:data});
  await state.uploader.getByRole("button",{name:"Upload file",exact:true}).click();
  await expect(state.uploader.getByRole("button",{name:"Use uploaded file",exact:true})).toBeEnabled();
  expect(state.live.bytes.equals(data)).toBe(true);expect(state.live.chunks).toBeGreaterThan(1);
  const violations=await page.evaluate(async()=>(await window.axe.run()).violations.filter(v=>["serious","critical"].includes(v.impact)));
  expect(violations).toEqual([]);
  expect(await state.dialog.evaluate(element=>element.scrollWidth<=element.clientWidth)).toBe(true);
  await screenshot(page,testInfo,"source-upload-completed");
  await state.uploader.getByRole("button",{name:"Use uploaded file",exact:true}).click();
  await expect(state.dialog).toHaveCount(0);
  await expect(page.getByRole("textbox",{name:/^Dataset source/})).toHaveValue("/storage/training/uploads/fixture/data.jsonl");
  expect(state.common.errors).toEqual([]);
});

test("closing an upload pauses it and resume rejects a changed prefix",async({page},testInfo)=>{
  const state=await uploadFixture(page);state.live.confirmations=1;
  const data=Buffer.from('{"text":"Original source file with several records for resume"}\n');
  const choose=async bytes=>state.uploader.locator('input[type="file"]').setInputFiles({name:"data.jsonl",mimeType:"application/json",buffer:bytes});
  await choose(data);await state.uploader.getByRole("button",{name:"Upload file",exact:true}).click();
  await expect.poll(()=>state.live.bytes.length).toBe(16);
  await state.dialog.getByRole("button",{name:"Close storage browser",exact:true}).click();
  await expect.poll(()=>state.live.upload.status).toBe("paused");
  await state.browse.click();
  await expect(state.uploader.getByRole("button",{name:"Resume upload",exact:true})).toBeDisabled();
  const changed=Buffer.from(data);changed[0]=65;await choose(changed);
  await state.uploader.getByRole("button",{name:"Resume upload",exact:true}).click();
  await expect(state.uploader.getByRole("alert")).toContainText("differs from the confirmed storage prefix");
  expect(state.live.resumes).toBe(0);expect(state.live.bytes.equals(data.subarray(0,16))).toBe(true);
  await screenshot(page,testInfo,"source-upload-resume");
  state.live.confirmations=Infinity;await choose(data);
  await state.uploader.getByRole("button",{name:"Resume upload",exact:true}).click();
  await expect(state.uploader.getByRole("button",{name:"Use uploaded file",exact:true})).toBeEnabled();
  expect(state.live.bytes.equals(data)).toBe(true);expect(state.live.resumes).toBe(1);
  expect(state.common.errors).toEqual([]);
});

test("operator cancels a paused source upload without selecting its partial file",async({page})=>{
  const state=await uploadFixture(page);state.live.confirmations=0;
  await state.uploader.locator('input[type="file"]').setInputFiles({name:"data.jsonl",mimeType:"application/json",buffer:Buffer.from('{"text":"cancelled fixture"}\n')});
  await state.uploader.getByRole("button",{name:"Upload file",exact:true}).click();
  await expect(state.uploader.getByRole("button",{name:"Pause",exact:true})).toBeVisible();
  await state.uploader.getByRole("button",{name:"Pause",exact:true}).click();
  await expect(state.uploader.getByRole("button",{name:"Cancel upload",exact:true})).toBeVisible();
  await state.uploader.getByRole("button",{name:"Cancel upload",exact:true}).click();
  await expect.poll(()=>state.live.upload.status).toBe("cancelled");
  await expect(state.uploader.getByRole("button",{name:"Use uploaded file",exact:true})).toHaveCount(0);
  await state.dialog.getByRole("button",{name:"Close storage browser",exact:true}).click();
  await expect(page.getByRole("textbox",{name:/^Dataset source/})).toHaveValue("");
  expect(state.common.errors).toEqual([]);
});

test("operator browses storage folders and selects an input without typing a path", async ({ page }, testInfo) => {
  const state = await fixture(page, "training_operator");
  await page.route("**/api/v1/training/resources", route => route.fulfill({ contentType:"application/json", body:JSON.stringify({ storage_nodes:[{node_name:"store01",connected:true}], artifacts:[] }) }));
  const parameters = { type:"object", properties:{
    storage:{type:"string",title:"Source storage node",description:"Keep input data on this node.",format:"naim:storage"},
    dataset_source_type:{type:"string",title:"Source type",enum:["storage"],default:"storage"},
    dataset_source:{type:"string",title:"Dataset source",description:"Select a file or directory on the source storage node."},
  },required:["storage","dataset_source"],additionalProperties:false };
  await page.route("**/api/v1/training/plans**", route => route.fulfill({contentType:"application/json",body:JSON.stringify({plans:[{id:"example.storage",label:"Stored dataset path",parameters}]})}));
  let pending;
  await page.route("**/api/v1/training/storage/browse**", route => {
    if (route.request().method() === "POST") { pending=route.request().postDataJSON(); return route.fulfill({status:202,contentType:"application/json",body:JSON.stringify({assignment_id:42,status:"pending"})}); }
    const nested=Boolean(pending.relative_path);
    return route.fulfill({contentType:"application/json",body:JSON.stringify({status:"applied",node_name:"store01",listing:{
      path:nested?"/storage/training":"/storage",relative_path:nested?"training":"",more:nested && !pending.cursor,next_cursor:"speech-data.parquet",
      entries:nested?[pending.cursor?{name:"transcripts.jsonl",relative_path:"training/transcripts.jsonl",directory:false,size_bytes:128}:{name:"speech-data.parquet",relative_path:"training/speech-data.parquet",directory:false,size_bytes:1048576}]:[{name:"training",relative_path:"training",directory:true}],
    }})});
  });
  await page.goto("/training");
  await page.getByRole("button",{name:"New run",exact:true}).click();
  const browse=page.getByRole("button",{name:"Browse source storage",exact:true});
  await page.getByRole("combobox",{name:/^Source storage node/}).selectOption("store01");
  await browse.click();
  const dialog=page.getByRole("dialog",{name:"Choose a file or dataset folder",exact:true});
  await expect(dialog.getByRole("button",{name:"Use this folder",exact:true})).toBeDisabled();
  await dialog.getByRole("button",{name:"training",exact:true}).click();
  await expect(dialog.getByRole("button",{name:"speech-data.parquet",exact:true})).toBeVisible();
  expect(pending).toEqual({node_name:"store01",relative_path:"training",cursor:""});
  expect(await dialog.evaluate(element=>element.scrollWidth<=element.clientWidth)).toBe(true);
  const violations = await page.evaluate(async () => (await window.axe.run()).violations.filter(v => ["serious", "critical"].includes(v.impact)));
  expect(violations).toEqual([]);
  await screenshot(page,testInfo,"storage-browser");
  await dialog.getByRole("button",{name:"Next page",exact:true}).click();
  await expect(dialog.getByRole("button",{name:"transcripts.jsonl",exact:true})).toBeVisible();
  await dialog.getByRole("button",{name:"Previous page",exact:true}).click();
  await expect(dialog.getByRole("button",{name:"speech-data.parquet",exact:true})).toBeVisible();
  await dialog.getByRole("button",{name:"Select speech-data.parquet",exact:true}).click();
  await expect(dialog).toHaveCount(0);
  await expect(page.getByRole("textbox",{name:/^Dataset source/})).toHaveValue("/storage/training/speech-data.parquet");
  await expect(browse).toBeFocused();
  await browse.click();
  await page.keyboard.press("Escape");
  await expect(dialog).toHaveCount(0);
  await expect(browse).toBeFocused();
  expect(state.errors).toEqual([]);
});

test("administrator saves a scoped source profile and clears its secret field", async ({ page }, testInfo) => {
  const state = await fixture(page);
  const profiles = []; let submitted;
  await page.route("**/api/v1/training/resources", route => route.fulfill({contentType:"application/json",body:JSON.stringify({storage_nodes:[{node_name:"store01",connected:true}],credential_profiles:profiles})}));
  await page.route("**/api/v1/training/credentials**", route => {
    if (route.request().method() === "GET") return route.fulfill({contentType:"application/json",body:JSON.stringify({profiles})});
    submitted=route.request().postDataJSON();
    const {credentials,...profile}=submitted; profiles.push(profile);
    return route.fulfill({contentType:"application/json",body:JSON.stringify({profile})});
  });
  await page.goto("/training");
  await page.getByRole("button",{name:"New run",exact:true}).click();
  await page.getByRole("link", { name: "Training settings", exact: true }).click();
  const section=page.getByRole("region",{name:"Training source credentials",exact:true});
  await section.locator("summary").click();
  await section.getByRole("textbox",{name:"Profile name",exact:true}).fill("Research data");
  await section.getByLabel("Credential storage node",{exact:true}).selectOption("store01");
  await section.getByRole("textbox",{name:"Allowed source",exact:true}).fill("research/");
  await section.getByRole("checkbox",{name:"Use saved Hugging Face login",exact:true}).uncheck();
  const token=section.getByLabel("Hugging Face profile token",{exact:true});
  await token.fill("fixture-private-token");
  await section.getByRole("button",{name:"Save source profile",exact:true}).click();
  await expect(section).toContainText("Profile saved.");
  await expect(token).toHaveValue("");
  expect(submitted).toMatchObject({node_name:"store01",source_scope:"research/",credentials:{token:"fixture-private-token"}});
  expect(await section.innerText()).not.toContain("fixture-private-token");
  const violations=await page.evaluate(async()=>(await window.axe.run()).violations.filter(v=>["serious","critical"].includes(v.impact)));
  expect(violations).toEqual([]);
  await screenshot(page,testInfo,"source-credentials");
  expect(state.errors).toEqual([]);
});

test("operator can review resource caps before starting a draft", async ({ page }, testInfo) => {
  const state = await fixture(page, "training_operator");
  state.drafts.push({ id: "resource-draft", revision: 1, output_name: "Speech resource review", gpu_budget_hours: 2,
    graph: { nodes: [{ id: "model", type: "model", settings: { model_path: "/models/base" }, position: { x: 0, y: 0 } }], edges: [] } });
  await page.route("**/api/v1/training/drafts/resource-draft/estimate", route => route.fulfill({ contentType: "application/json", body: JSON.stringify({ revision: 1, estimate: {
    gpu_hour_cap: 3, budget_hours: 2, serial_duration_cap_minutes: 180, budget_covers_all_caps: false,
    explanation: "Training has action limits. Other operations run until complete. GPU checks use the same experiment budget.",
    actions: [{ block_id: "train", label: "Train reader", node_name: "buildhost", gpu_ids: ["0"], duration_cap_minutes: 60, max_steps: 1000, gpu_hour_cap: 1, resource_minimums: {} }, { block_id: "check", label: "Complete speech check", node_name: "buildhost", gpu_ids: ["0"], duration_cap_minutes: null, max_steps: null, gpu_hour_cap: null, resource_minimums: {} }],
  } }) }));
  await page.goto("/training");
  await page.getByRole("button", { name: "New run", exact: true }).click();
  await page.getByLabel("Open a saved draft", { exact: true }).selectOption("resource-draft");
  await page.getByRole("button", { name: "Estimate resources", exact: true }).click();
  const estimate = page.getByRole("region", { name: "Training resource estimate", exact: true });
  await expect(estimate).toContainText("The experiment budget is below the sum of training limits.");
  await estimate.getByText("Limits for each action", { exact: true }).click();
  await expect(estimate.getByRole("table")).toContainText("Train reader");
  await expect(estimate.getByRole("table")).toContainText("Until complete");
  await expect(estimate.getByRole("table")).toContainText("Shared experiment budget");
  expect(await page.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(await page.evaluate(() => document.documentElement.clientWidth));
  await screenshot(page, testInfo, "resource-estimate");
  await page.getByLabel("Run name", { exact: true }).fill("Updated resource review");
  await expect(estimate).toHaveCount(0);
  expect(state.errors).toEqual([]);
});

test("unmet quality goals retain an experimental model with reasons", async ({ page }, testInfo) => {
  const state = await fixture(page);
  state.runs.push({ id: "experimental-review", kind: "run", output_name: "Completed model experiment", status: "completed", completed_stages: 1, total_stages: 1,
    graph: { nodes: [{ id: "save", type: "publish", settings: {}, position: { x: 0, y: 0 } }], edges: [] },
    budget: { limit_hours: 2, used_hours: 1, reserved_hours: 0, remaining_hours: 1 }, stages: [{ key: "save", label: "Save model", status: "completed", result: {
      library_run_id: "experimental-review", library_name: "Experimental reader", model_path: "/models/experimental-reader", storage_publication: { node_name: "store01", status: "verified" },
      acceptance: { status: "experimental", reasons: ["The declared quality goal was not met.", "Target model loading has not been verified."] },
    } }] });
  await page.goto("/training?run=experimental-review");
  await expect(page.getByText("Experimental model", { exact: true })).toBeVisible();
  await page.getByText("Acceptance details", { exact: true }).click();
  await expect(page.getByText("The declared quality goal was not met.", { exact: true })).toBeVisible();
  await screenshot(page, testInfo, "experimental-model");
  expect(state.errors).toEqual([]);
});

for (const profileOnly of [false, true]) {
test(`registered results show saved files and ${profileOnly ? "intentional resource profile" : "acceptance failure"}`, async ({ page }, testInfo) => {
  const blocks = ["restore", "evaluate", "acceptance"].map(id => ({type:`runtime.example.${id}`,label:id,description:"A registered operation.",inputs:[],outputs:[],fields:[]}));
  const state = await fixture(page, "training_operator", blocks);
  state.runs.push({id:"registered-results",kind:"run",output_name:"Registered model results",status:"completed",completed_stages:3,total_stages:3,
    graph:{nodes:blocks.map((block,index)=>({id:block.label,type:block.type,settings:{},position:{x:index*330,y:0}})),edges:[]},
    executors:[{id:"example",operations:[{id:"evaluate",outputs:[{key:"report",label:"Final validation"}],metrics:[{key:"accuracy",label:"Classification accuracy · fraction"}]}]}],
    stages:[{key:"restore",label:"Restore dataset",status:"completed",result:{outputs:{output:{kind:"dataset",format:"naim-records-v1",sha256:"version-a",file_count:12,size_bytes:2097152,splits:{train:8,validation:2,test:2},storage_publication:{node_name:"store01",status:"verified"}}}}},
      {key:"evaluate",label:"Check classifier",status:"completed",job:{node_name:"buildhost"},result:{outputs:{report:{kind:"report",complete:true,split:"test",evaluation:{accuracy:.975}}}}},
      {key:"acceptance",label:"Accept model",status:"completed",result:{outputs:{checks:{kind:"report",complete:true,passed:false,status:"experimental",reasons:["The model is a resource profile, not a final training result."]}}}}]});
  if (profileOnly) {
    state.runs[0].stages[0].result.outputs.model = {kind:"model",profile_only:true,sha256:"profile-model",file_count:17,size_bytes:2097152};
    state.runs[0].stages[0].result.outputs.source = {kind:"model",sha256:"unmarked-input-model"};
  }
  state.runs[0].stages[0].job={phase:"completed",latest_metrics:{step:2944}};
  await page.goto("/training?run=registered-results");
  const results=page.getByRole("region",{name:"Experiment results",exact:true});
  await expect(results.getByRole("region",{name:"Saved outputs"})).toContainText("store01 · verified");
  const table=results.getByRole("table",{name:"Measured executor results"});
  await expect(table).toContainText("Classification accuracy · fraction");
  await expect(table).toContainText("0.975");
  await expect(table).toContainText("Final validation");
  if (profileOnly) {
    await expect(results).toContainText("Resource profile completed. Saved models are experimental and excluded from automatic selection.");
    await expect(results).not.toContainText("One or more acceptance checks did not pass.");
  } else await expect(results).toContainText("One or more acceptance checks did not pass.");
  const alignment = await results.locator(".training-run-stats").first().evaluate(list => {
    const items=[...list.children];const box=element=>element.getBoundingClientRect();
    return {aligned:items.every(item=>Math.abs(box(item.querySelector("dt")).left-box(item.querySelector("dd")).left)<1),first:box(items[0]).top,second:box(items[1]).top};
  });
  expect(alignment.aligned).toBe(true);
  if(page.viewportSize().width>=1000) expect(Math.abs(alignment.first-alignment.second)).toBeLessThan(1);
  await results.getByText("Acceptance details",{exact:true}).click();
  await expect(results).toContainText("The model is a resource profile, not a final training result.");
  expect(await page.evaluate(()=>document.documentElement.scrollWidth)).toBeLessThanOrEqual(await page.evaluate(()=>document.documentElement.clientWidth));
  await page.getByRole("button",{name:"Graph",exact:true}).click();
  await expect(page.locator('.react-flow__node[data-id="restore"]')).not.toContainText("step 2944");
  await screenshot(page,testInfo,profileOnly ? "resource-profile-results" : "registered-results");
  expect(state.errors).toEqual([]);
});
}


test("shared budgets can be created, attached and raised without changing the run allowance", async ({ page }, testInfo) => {
  const state = await fixture(page, "training_operator");
  await page.goto("/training");
  await page.getByRole("button", { name:"New run", exact:true }).click();
  await page.getByRole("button", { name:"Create speech workflow", exact:true }).click();
  await page.getByLabel("Responsible user", { exact:true }).fill("operator");
  await page.getByText("Create a shared budget", { exact:true }).click();
  await page.getByLabel("Shared budget name", { exact:true }).fill("Complete model acceptance");
  await page.getByLabel("Shared limit · GPU-hours", { exact:true }).fill("8");
  await page.getByRole("button", { name:"Create and select budget", exact:true }).click();
  await expect(page.getByLabel("Experiment budget", { exact:true })).toHaveValue("budget-1");
  await page.getByRole("button", { name:"Save draft", exact:true }).click();
  await expect.poll(() => state.drafts[0]?.experiment_budget_id).toBe("budget-1");
  expect(state.budgets[0].owner_username).toBe("operator");
  await screenshot(page, testInfo, "shared-budget-draft");
  const group = state.budgets[0];
  Object.assign(group, { used_hours:6, reserved_hours:2, remaining_hours:0, confirmation_pending_count:1,
    allocations:[{ id:"lease-1", run_id:"related-run", job_id:"related-action", run_name:"Related experiment",
      job_name:"Model checks", node_name:"gpu01", state:"active", confirmation_required:true,
      maximum_gpu_ms:8 * 3600000, observed_gpu_ms:6 * 3600000 }] });
  const draft = state.drafts[0];
  const run = { id:"shared-budget-run", kind:"run", output_name:"Waiting for shared GPU time", graph:draft.graph,
    status:"queued", completed_stages:0, total_stages:draft.graph.nodes.length,
    budget:{ limit_hours:2, used_hours:0, reserved_hours:0, remaining_hours:2 }, experiment_budget:group,
    stages:draft.graph.nodes.map(node => ({ key:node.id, label:catalogue.blocks.find(item => item.type === node.type).label,
      status:node.type === "train" ? "awaiting_budget" : "pending",
      ...(node.type === "train" ? { budget_wait:"The shared experiment GPU budget has insufficient unreserved time." } : {}) })) };
  state.runs.push(run);
  await page.goto("/training?run=shared-budget-run");
  const summary = page.getByRole("region", { name:"Shared experiment budget", exact:true });
  await expect(summary).toContainText("Complete model acceptance");
  await expect(summary.locator("dl")).toContainText("Reserved · GPU-h2");
  await expect(summary.locator("dl")).toContainText("Unspent · GPU-h2");
  await expect(summary).toContainText("await worker confirmation of release");
  await summary.getByText("Allocations and limit changes", { exact:true }).click();
  await expect(summary.getByRole("table", { name:"GPU allocations across related runs", exact:true })).toContainText("Release unconfirmed");
  await page.getByRole("button", { name:"Steps", exact:true }).click();
  await page.locator(".wf-step").filter({ hasText:"Train model" }).click();
  await expect(page.getByRole("complementary", { name:"Selected action", exact:true })).toContainText("Open the shared budget above");
  // Move focus before the pending mobile inspector focus runs.
  await page.evaluate(() => {
    document.querySelector(".wf-step.is-selected").click();
    [...document.querySelectorAll("summary")].find(item => item.textContent === "Increase the shared limit").focus();
  });
  await page.evaluate(() => new Promise(requestAnimationFrame));
  await expect(summary.getByText("Increase the shared limit", { exact:true })).toBeFocused();
  await page.keyboard.press("Enter");
  await summary.getByLabel("New shared limit · GPU-hours", { exact:true }).fill("9");
  await screenshot(page, testInfo, "shared-budget-wait");
  await summary.getByRole("button", { name:"Save shared limit", exact:true }).click();
  await expect.poll(() => state.budgets[0].limit_hours).toBe(9);
  await expect(summary.locator("dl")).toContainText("Available to reserve · GPU-h1");
  await expect(summary.getByRole("table", { name:"Budget limit changes", exact:true })).toContainText("operator");
  await expect(page.getByLabel("Run budget · GPU-hours", { exact:true })).toHaveValue("2");
  expect(state.recoveries).toEqual([]);
  expect(state.errors).toEqual([]);
  await screenshot(page, testInfo, "shared-budget-increased");
});

async function nativeRecoveryFixture(page, configure = () => {}) {
  const block={type:"runtime.example.train",label:"Train a model",category:"train",description:"Train with checked inputs and native state.",
    inputs:[{key:"model",type:"model"},{key:"checkpoint",type:"checkpoint",required:false}],
    outputs:[{key:"model",type:"model"},{key:"checkpoint",type:"checkpoint",required:false}],fields:[
      {key:"node_name",label:"Execution node",type:"node",default:"buildhost",help:"Run on this node."},
      {key:"gpu_ids",label:"CUDA GPUs",type:"gpus",default:["0"],help:"Use the selected devices."},
      {key:"max_minutes",label:"Maximum duration",type:"number",default:30,min:1,help:"Stop at this duration."},
      {key:"parameters",label:"Operation settings",type:"schema",default:{learning_rate:.00005,max_steps:100},schema:{type:"object",properties:{
        learning_rate:{type:"number",title:"Learning rate",default:.00005,exclusiveMinimum:0,description:"Size of each update."},
        max_steps:{type:"integer",title:"Optimizer step limit",default:100,minimum:1,description:"Maximum updates."}},required:["learning_rate","max_steps"],additionalProperties:false}}
    ]};
  const state=await fixture(page,"training_operator",[block]);
  await page.route("**/api/v1/training/jobs/native-attempt-2/*",route=>{
    const stream=new URL(route.request().url()).pathname.split("/").at(-1);
    const payload=stream==="metrics"?{step:25,loss:.5,ts:1792330000}:
      stream==="logs"?{level:"error",message:"Training stopped after a complete native save.",ts:1792330001}:
      {phase:"failed",ts:1792330001};
    return route.fulfill({contentType:"application/json",body:JSON.stringify({events:[{sequence:1,payload}]})});
  });
  const checkpoint="a".repeat(64),model="b".repeat(64),unavailable="c".repeat(64);
  const parameters={learning_rate:.00005,max_steps:100};
  const job={id:"native-attempt-2",node_name:"buildhost",method:"executor_run",status:"failed",phase:"failed",connection:{state:"connected"},
    training_config:{executor_operation:"train",executor_parameters:parameters,max_runtime_seconds:1800,executor_manifest:{operations:[{id:"train",metrics:[{key:"loss",label:"Training loss"}]}]}}};
  state.executionJobs.push(job);
  const graph={nodes:[{id:"training",type:block.type,label:"Train a model",position:{x:0,y:0},settings:{node_name:"buildhost",gpu_ids:["0"],max_minutes:30,parameters}}],edges:[]};
  state.runs.push({id:"native-recovery",kind:"run",output_name:"Native training recovery · interface fixture",status:"failed",completed_stages:0,total_stages:1,
    operator:{username:"operator"},storage_node:"store01",budget:{limit_hours:2,used_hours:.25,reserved_hours:0,remaining_hours:1.75},graph,
    stages:[{key:"training",label:"Train a model",status:"failed",job_id:job.id,job_ids:["native-attempt-1",job.id],job,
      recovery_options:[{mode:"full_state",version:checkpoint,step:25,attempt:1,gpu_count:1,parameters:{learning_rate:.00002,max_steps:100},compatible:true},
        {mode:"weights_only",version:model,attempt:1,compatible:true},
        {mode:"full_state",version:unavailable,step:50,attempt:2,compatible:false,reason:"This saved state uses a different pinned runtime or operation."}]}]});
  configure({state,block});
  await page.goto("/training?run=native-recovery");
  const panel=page.getByRole("complementary",{name:"Selected action",exact:true});
  await expect(panel.getByLabel("Start this attempt from",{exact:true})).toBeVisible();
  await expect(page.locator('[aria-label="Training workflow"]:visible').getByLabel("Output storage",{exact:true})).toHaveValue("store01");
  return {state,panel,checkpoint,model,unavailable,graph,block};
}

async function executorUpdateFixture(page, configure = () => {}) {
  return nativeRecoveryFixture(page, ({state,block}) => {
    const original=structuredClone(block),updated=structuredClone(block);
    updated.fields.find(field=>field.key==="parameters").schema.properties.revision_note={type:"string",title:"Revision note",default:"updated",description:"A parameter supplied by the registered update."};
    state.runs[0].stages[0].executor_versions=[{sha256:"1".repeat(64),version:"6",image:"example.invalid/runtime@sha256:"+"a".repeat(64),original:true,compatible:true,definition:original},
      {sha256:"2".repeat(64),version:"7",image:"example.invalid/runtime@sha256:"+"b".repeat(64),original:false,compatible:true,definition:updated}];
    configure({state,block});
  });
}

test("executor recovery selects a registered update for one new attempt",async({page},testInfo)=>{
  const {state,panel,graph}=await executorUpdateFixture(page);
  const before=structuredClone(graph);
  await panel.getByLabel("Executor for this attempt",{exact:true}).selectOption("2".repeat(64));
  const note=panel.getByRole("textbox",{name:"Revision note",exact:true});
  await expect(note).toHaveValue("updated");
  await note.fill("Checked update");
  await panel.getByRole("button",{name:"Explain Attempt executor",exact:true}).click();
  await expect(page.getByRole("dialog",{name:"Attempt executor explanation"})).toContainText("Earlier attempts and other actions");
  await page.keyboard.press("Escape");
  await panel.getByLabel("Executor for this attempt",{exact:true}).scrollIntoViewIfNeeded();
  await screenshot(page,testInfo,"executor-recovery-registered-update",{fullPage:false});
  await panel.getByRole("button",{name:"Start a new attempt",exact:true}).click();
  await expect.poll(()=>state.recoveries.length).toBe(1);
  expect(state.recoveries[0]).toMatchObject({action:"new_attempt",executor_update:"2".repeat(64),update_pending_executor:false,use_current_runtime:false,settings:{parameters:{revision_note:"Checked update"}}});
  expect(graph).toEqual(before);
  expect(state.errors).toEqual([]);
});

test("executor recovery explicitly updates connected pending actions",async({page})=>{
  const {state,panel}=await executorUpdateFixture(page);
  await expect(panel.getByLabel("Update connected pending actions",{exact:true})).toHaveCount(0);
  await panel.getByLabel("Executor for this attempt",{exact:true}).selectOption("2".repeat(64));
  const pending=panel.getByLabel("Update connected pending actions",{exact:true});
  await expect(pending).not.toBeChecked();
  await pending.check();
  await panel.getByRole("button",{name:"Explain Connected executor updates",exact:true}).click();
  await expect(page.getByRole("dialog",{name:"Connected executor updates explanation"})).toContainText("before it saves any changes");
  await page.keyboard.press("Escape");
  await panel.getByRole("button",{name:"Start a new attempt",exact:true}).click();
  await expect.poll(()=>state.recoveries.length).toBe(1);
  expect(state.recoveries[0]).toMatchObject({action:"new_attempt",executor_update:"2".repeat(64),update_pending_executor:true});
  expect(state.errors).toEqual([]);
});

test("executor recovery requires a new choice after the registered version changes",async({page},testInfo)=>{
  const {state,panel}=await executorUpdateFixture(page);
  const version=panel.getByLabel("Executor for this attempt",{exact:true});
  await version.selectOption("2".repeat(64));
  const update=state.runs[0].stages[0].executor_versions[1];
  update.sha256="3".repeat(64);update.version="8";
  await expect(panel.getByRole("alert").filter({hasText:"The registered executor changed"})).toBeVisible({timeout:10000});
  const start=panel.getByRole("button",{name:"Start a new attempt",exact:true});
  await expect(start).toBeDisabled();
  await version.scrollIntoViewIfNeeded();
  await screenshot(page,testInfo,"executor-recovery-version-changed",{fullPage:false});
  await version.selectOption("1".repeat(64));
  await expect(start).toBeEnabled();
  expect(state.recoveries).toEqual([]);
  expect(state.errors).toEqual([]);
});

test("executor recovery keeps complete state on the recorded executor",async({page},testInfo)=>{
  const {state,panel,checkpoint}=await executorUpdateFixture(page);
  const version=panel.getByLabel("Executor for this attempt",{exact:true});
  await version.selectOption("2".repeat(64));
  await panel.getByLabel("Start this attempt from",{exact:true}).selectOption(`full_state:${checkpoint}`);
  await expect(version).toHaveValue("1".repeat(64));
  await expect(version).toBeDisabled();
  await expect(panel.getByRole("textbox",{name:"Revision note",exact:true})).toHaveCount(0);
  await version.scrollIntoViewIfNeeded();
  await screenshot(page,testInfo,"executor-recovery-complete-state-pinned",{fullPage:false});
  await panel.getByRole("button",{name:"Continue training",exact:true}).click();
  await expect.poll(()=>state.recoveries.length).toBe(1);
  expect(state.recoveries[0].executor_update).toBeUndefined();
  expect(state.recoveries[0].recovery_input).toEqual({mode:"full_state",version:checkpoint});
  expect(state.errors).toEqual([]);
});

test("executor recovery shows the original image of older complete state",async({page},testInfo)=>{
  const {state,panel,checkpoint}=await executorUpdateFixture(page,({state})=>{
    const stage=state.runs[0].stages[0];
    stage.recovery_options[0].executor={...stage.executor_versions[0],sha256:"9".repeat(64),version:"5",image:"example.invalid/runtime@sha256:"+"c".repeat(64)};
  });
  await panel.getByLabel("Start this attempt from",{exact:true}).selectOption(`full_state:${checkpoint}`);
  const version=panel.getByLabel("Executor for this attempt",{exact:true});
  await expect(version).toHaveValue("9".repeat(64));
  await expect(version).toBeDisabled();
  await expect(version.locator('option:checked')).toHaveText("Recorded executor · 5");
  await version.scrollIntoViewIfNeeded();
  await screenshot(page,testInfo,"executor-recovery-older-state-image",{fullPage:false});
  await panel.getByRole("button",{name:"Continue training",exact:true}).click();
  await expect.poll(()=>state.recoveries.length).toBe(1);
  expect(state.recoveries[0].executor_update).toBeUndefined();
  expect(state.errors).toEqual([]);
});

test("native recovery keeps complete state separate from model weights",async({page},testInfo)=>{
  const {state,panel,checkpoint,graph}=await nativeRecoveryFixture(page);
  const before=structuredClone(graph);
  await expect(panel.locator('.wf-type[data-type="checkpoint"]').first()).toHaveText("↺Training state");
  const source=panel.getByLabel("Start this attempt from",{exact:true});
  await source.selectOption(`full_state:${checkpoint}`);
  await expect(panel.getByRole("spinbutton",{name:/^Learning rate/})).toBeDisabled();
  await expect(panel.getByRole("spinbutton",{name:/^Learning rate/})).toHaveValue("0.00002");
  await expect(panel.getByLabel("Maximum duration",{exact:true})).toBeEnabled();
  await panel.getByRole("button",{name:"Explain Recovery source",exact:true}).click();
  await expect(page.getByRole("dialog",{name:"Recovery source explanation",exact:true})).toContainText("data position");
  await page.keyboard.press("Escape");
  await expect(panel.getByRole("button",{name:"Explain Recovery source",exact:true})).toBeFocused();
  await panel.locator(".wf-recovery").scrollIntoViewIfNeeded();
  await screenshot(page,testInfo,"native-recovery-full-state",{fullPage:false});
  await panel.getByRole("button",{name:"Continue training",exact:true}).click();
  expect(state.recoveries.at(-1)).toMatchObject({action:"new_attempt",use_current_runtime:false,
    recovery_input:{mode:"full_state",version:checkpoint}});
  expect(state.recoveries.at(-1).settings?.parameters).toBeUndefined();
  expect(graph).toEqual(before);
  expect(state.errors).toEqual([]);
});

test("native recovery explains unavailable state and starts fresh optimization from weights",async({page},testInfo)=>{
  const {state,panel,checkpoint,model,unavailable}=await nativeRecoveryFixture(page);
  const source=panel.getByLabel("Start this attempt from",{exact:true});
  await expect(source.locator(`option[value="full_state:${unavailable}"]`)).toBeDisabled();
  await panel.getByText("Why some saved outputs are unavailable",{exact:true}).focus();
  await page.keyboard.press("Enter");
  await expect(panel.getByText(/Step 50 · Attempt 2: This saved state uses a different pinned runtime/)).toBeVisible();
  await source.selectOption(`full_state:${checkpoint}`);
  await source.selectOption(`weights_only:${model}`);
  await expect(panel.getByRole("spinbutton",{name:/^Learning rate/})).toBeEnabled();
  await panel.getByRole("spinbutton",{name:/^Learning rate/}).fill("0.00008");
  await panel.locator(".wf-recovery").scrollIntoViewIfNeeded();
  await screenshot(page,testInfo,"native-recovery-model-weights",{fullPage:false});
  await panel.getByRole("button",{name:"Start from model weights",exact:true}).click();
  expect(state.recoveries.at(-1)).toMatchObject({action:"new_attempt",
    recovery_input:{mode:"weights_only",version:model},settings:{parameters:{learning_rate:.00008}}});
  expect(state.errors).toEqual([]);
});

test("opening a run keeps focus that moved into the run before the reveal",async({page})=>{
  await page.addInitScript(()=>{
    const frame=window.requestAnimationFrame.bind(window);let held=[];
    window.requestAnimationFrame=callback=>{if(!held)return frame(callback);held.push(callback);return 0;};
    window.__releaseFrames=()=>{const callbacks=held;held=null;callbacks.forEach(callback=>frame(callback));};
  });
  const {panel}=await nativeRecoveryFixture(page);
  const summary=panel.getByText("Why some saved outputs are unavailable",{exact:true});
  await summary.focus();
  await page.evaluate(()=>{window.__releaseFrames();return new Promise(resolve=>requestAnimationFrame(()=>requestAnimationFrame(resolve)));});
  await expect(summary).toBeFocused();
  await page.keyboard.press("Enter");
  await expect(panel.getByText(/Step 50 · Attempt 2: This saved state uses a different pinned runtime/)).toBeVisible();
});

test("native recovery shows the next attempt as queued without old failure activity",async({page},testInfo)=>{
  const {state,panel,checkpoint}=await nativeRecoveryFixture(page);
  const run=state.runs[0],stage=run.stages[0];
  run.status="running";stage.status="queued";stage.recovery_pending=true;
  stage.recovery_input={mode:"full_state",version:checkpoint,step:25,input_key:"checkpoint",
    parameters:{learning_rate:.00002,max_steps:100},inputs:{dataset:{kind:"dataset",sha256:"d".repeat(64)}}};
  await expect(panel.getByRole("heading",{name:"Next attempt source",exact:true})).toBeVisible({timeout:10000});
  await expect(panel.getByRole("status")).toContainText("The next attempt is queued");
  await expect(panel.getByRole("spinbutton",{name:/^Learning rate/})).toBeDisabled();
  await expect(panel.getByRole("spinbutton",{name:/^Learning rate/})).toHaveValue("0.00002");
  await expect(panel.getByRole("button",{name:"Continue training",exact:true})).toHaveCount(0);
  await expect(page.getByRole("region",{name:"Selected action progress",exact:true})).toHaveCount(0);
  const sources=panel.getByRole("region",{name:"Attempt starting point",exact:true});
  await sources.getByText("Verified source versions",{exact:true}).click();
  await expect(sources).toContainText("d".repeat(64));
  await sources.scrollIntoViewIfNeeded();
  await screenshot(page,testInfo,"native-recovery-queued",{fullPage:false});
  expect(state.recoveries).toEqual([]);
});


test("model report keeps measured resources and missing values readable", async ({ page }, testInfo) => {
  const state = await fixture(page, "training_operator");
  const report = { format:"naim-model-report-v1", kind:"report", complete:true,
    model:{name:"Saved reader · measurement fixture"}, package:{size_bytes:1677076694,quantization:"none"},
    measurements:[{node_name:"buildhost",split:"test",hardware:{gpu_name:"NVIDIA RTX PRO 6000 Blackwell",architecture:"x86_64"},
      precision:{bfloat16:100,float32:20},process_peak_rss_bytes:4294967296,load_and_warmup_seconds:8.2,
      evaluation:{peak_allocated_mib:2300,peak_reserved_mib:5200,languages:{en:{clips:20691,wer:.14,cer:.08,real_time_factor:.004,latency_p95_seconds:.020}}}},
      {node_name:"buildhost",split:"accented-test",hardware:{},evaluation:{invalid_source_audio:13}}],
    missing_measurements:["A connected check has no hardware measurements."],
    memory_scope:"Observed process RAM and Torch allocator peaks. These are not guaranteed minimum machine requirements."};
  state.runs.push({id:"measured-report",kind:"run",output_name:"Measured model report",status:"completed",completed_stages:1,total_stages:1,
    graph:{nodes:[{id:"report",type:"model_report",settings:{},position:{x:0,y:0}}],edges:[]},
    catalogue,budget:{limit_hours:11,used_hours:1,reserved_hours:0,remaining_hours:10},
    stages:[{key:"report",label:"Model report",status:"completed",result:report}]});
  await page.goto("/training?run=measured-report");
  const card=page.getByRole("region",{name:"Model report",exact:true}).first();
  await expect(card).toContainText("1.56 GiB");
  await expect(card).toContainText("Not quantized");
  await expect(card).toContainText("250× real time");
  await expect(card).toContainText("Not reported");
  await expect(card).toContainText("Invalid audio included in scoring: 13");
  expect(await page.evaluate(()=>document.documentElement.scrollWidth)).toBeLessThanOrEqual(await page.evaluate(()=>document.documentElement.clientWidth));
  await screenshot(page,testInfo,"measured-model-report");
  expect(state.errors).toEqual([]);
});


test("opening a run reveals its details below a long History list", async ({ page }) => {
  const state = await fixture(page, "training_operator");
  state.runs.push({id:"focus-target",kind:"run",output_name:"Focus target",status:"completed",completed_stages:1,total_stages:1,
    graph:{nodes:[{id:"model",type:"model",settings:{model_path:"/models/checked"},position:{x:0,y:0}}],edges:[]},catalogue,
    budget:{limit_hours:0},stages:[{key:"model",status:"completed",result:{complete:true}}]});
  for (let i=0;i<100;i++) state.runs.push({id:`older-${i}`,kind:"job",output_name:`Older run ${i}`,status:"completed",method:"dataset_prepare"});
  await page.goto("/training");
  await page.locator(".training-run-list").getByRole("button").filter({hasText:"Focus target"}).click();
  const panel=page.getByRole("region",{name:"Selected training run",exact:true});
  await expect(panel).toBeFocused();
  await expect.poll(async()=>Math.round((await panel.boundingBox()).y)).toBeLessThan(100);
  await page.getByRole("button",{name:"Steps",exact:true}).waitFor();
  expect(state.errors).toEqual([]);
});


test("training storage previews local cleanup and keeps retention reasons visible", async ({page}, testInfo) => {
  const operation = { type:"runtime.storage-fixture.check", label:"Storage check", inputs:[], output:"report", fields:[] };
  const state = await fixture(page, "admin", [operation]);
  const graph = { nodes:[{id:"check",type:operation.type,settings:{node_name:"buildhost"},position:{x:0,y:0}}], edges:[] };
  state.runs.push({id:"storage-run",kind:"run",output_name:"Storage lifecycle · interface fixture",status:"running",completed_stages:0,total_stages:1,phase:"Waiting for storage",operator:{username:"operator"},storage_node:"store01",graph,
    budget:{limit_hours:24,used_hours:3.2,reserved_hours:0,remaining_hours:20.8},stages:[{key:"check",label:"Storage check",status:"queued",manual_status:"pending",job_ids:[]}]});
  const gib = value => value * 1024 ** 3;
  const nodes = [{node_name:"buildhost",measurement_status:"current",pressure:true,free_bytes:gib(24),reserved_bytes:gib(8),reserve_bytes:gib(128),cache:{allocated_bytes:gib(80),reclaimable_bytes:gib(40)},policy:{automatic_cleanup:true,reserve_gib:32,reserve_percent:10}}];
  let plan = {id:"local-plan",state:"preview",items:[{job_id:"checked-old-working-copy",state:"pending"}],retained:[{job_id:"active-workspace",reason:"Another Training action uses this workspace."}]};
  let executions = 0; let saves = 0;
  await page.route("**/training/runs/storage-run/storage/*", route => {
    const kind = new URL(route.request().url()).pathname.split("/").pop();
    if (kind === "execute") { executions++; plan = {...plan,state:"completed",items:[{...plan.items[0],state:"released"}]}; }
    return route.fulfill({contentType:"application/json",body:JSON.stringify(kind === "status" && route.request().method() === "GET" ? {nodes} : {plan})});
  });
  await page.route("**/training/storage/policy/buildhost", route => { saves++; nodes[0].policy=route.request().postDataJSON(); return route.fulfill({contentType:"application/json",body:JSON.stringify({policy:nodes[0].policy})}); });
  await page.goto("/training?run=storage-run");
  const panel = page.getByRole("region",{name:"Training storage",exact:true});
  await expect(panel).toContainText("Low free space");
  await expect(panel).toContainText("24 GiB");
  await panel.getByRole("button",{name:"Preview local cleanup",exact:true}).click();
  await expect(panel).toContainText("Workspaces selected: 1. Retained: 1");
  await panel.getByText("Workspaces and retention reasons",{exact:true}).click();
  await expect(panel).toContainText("Another Training action uses this workspace.");
  await screenshot(page,testInfo,"training-storage-cleanup-preview");
  await panel.getByRole("button",{name:"Release previewed local copies",exact:true}).click();
  await expect(panel).toContainText("Local cleanup: completed");
  expect(executions).toBe(1);
  await panel.getByText("Storage settings · buildhost",{exact:true}).focus();
  await page.keyboard.press("Enter");
  await panel.getByLabel("Minimum free reserve · GiB",{exact:true}).fill("48");
  await panel.getByRole("button",{name:"Save storage settings",exact:true}).click();
  await expect.poll(()=>saves).toBe(1);
  expect(nodes[0].policy.reserve_gib).toBe(48);
  await screenshot(page,testInfo,"training-storage-policy");
  await page.addScriptTag({content:axe.source});
  const accessibility = await page.evaluate(async () => window.axe.run(document.querySelector(".wf-storage-summary"), {runOnly:{type:"tag",values:["wcag2a","wcag2aa","wcag21aa"]}}));
  expect(accessibility.violations).toEqual([]);
  expect(state.errors).toEqual([]);
});
