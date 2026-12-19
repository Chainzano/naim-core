import { expect, test } from "@playwright/test";
import { planes } from "../src/planeEditor/planeContract.testdata.js";
import { generatedPlane, openMoreSettings, planeEditorPayload, planeField } from "./planeEditorRoutes.js";

async function capturePrism(page, name) {
  if (!process.env.NAIM_PRISM_GALLERY) return;
  const { mkdir } = await import("node:fs/promises");
  await mkdir(process.env.NAIM_PRISM_GALLERY, { recursive:true });
  const size = page.viewportSize();
  const fullPage = !(await page.getByRole("dialog").count());
  // A full-page capture records the sticky navigation rail at the scroll position.
  if (fullPage) await page.evaluate(() => window.scrollTo(0, 0));
  await page.screenshot({ path:`${process.env.NAIM_PRISM_GALLERY}/${test.info().project.name}-${size.width}-${name}.png`, fullPage });
}

const LONG_SOURCE_PATH =
  "/mnt/sample-pool/naim/storage/gguf/Qwen/Qwen3.6-35B-A3B/Qwen3.6-35B-A3B-Q8_0.gguf";

const modelLibraryItem = {
  name: "Qwen3.6-35B-A3B Q8_0",
  model_id: "Qwen/Qwen3.6-35B-A3B",
  node_name: "store01",
  path: LONG_SOURCE_PATH,
  paths: [LONG_SOURCE_PATH],
  format: "gguf",
  quantization: "Q8_0",
  size_bytes: 36_903_140_320,
  status: "completed",
};

const modelLibraryStressItems = [
  {
    name: "Qwen3.6-35B-A3B base GGUF with extremely long operator-facing display name",
    model_id: "Qwen/Qwen3.6-35B-A3B",
    node_name: "store01",
    root: "/mnt/sample-pool/naim/storage/gguf",
    path: "/mnt/sample-pool/naim/storage/gguf/Qwen/Qwen3.6-35B-A3B/base/Qwen3.6-35B-A3B-base-00001-of-00001.gguf",
    paths: [
      "/mnt/sample-pool/naim/storage/gguf/Qwen/Qwen3.6-35B-A3B/base/Qwen3.6-35B-A3B-base-00001-of-00001.gguf",
    ],
    format: "gguf",
    kind: "file",
    quantization: "base",
    size_bytes: 72_400_000_000,
    status: "completed",
    referenced_by: ["maglev-service-buildhost", "maglev-service-gpu01"],
  },
  {
    name: "Qwen3.6-35B-A3B Q8_0",
    model_id: "Qwen/Qwen3.6-35B-A3B",
    node_name: "store01",
    root: "/mnt/sample-pool/naim/storage/gguf",
    path: LONG_SOURCE_PATH,
    paths: [LONG_SOURCE_PATH],
    format: "gguf",
    kind: "file",
    quantization: "Q8_0",
    quantized_from_path:
      "/mnt/sample-pool/naim/storage/gguf/Qwen/Qwen3.6-35B-A3B/base/Qwen3.6-35B-A3B-base-00001-of-00001.gguf",
    size_bytes: 36_903_140_320,
    status: "completed",
  },
  {
    name: "Qwen3.6-35B-A3B vLLM FP8 runtime directory",
    model_id: "Qwen/Qwen3.6-35B-A3B",
    node_name: "buildhost",
    root: "/mnt/demo-volume/naim/models/vllm",
    path: "/mnt/demo-volume/naim/models/vllm/Qwen/Qwen3.6-35B-A3B-fp8-runtime-directory-with-long-name",
    paths: [
      "/mnt/demo-volume/naim/models/vllm/Qwen/Qwen3.6-35B-A3B-fp8-runtime-directory-with-long-name",
    ],
    format: "model-directory",
    kind: "directory",
    quantization: "base",
    size_bytes: 58_500_000_000,
    status: "completed",
  },
  {
    name: "Qwen3-TTS Russian Female Production Voice",
    model_id: "voice/qwen3-tts/ru-female-production",
    node_name: "store01",
    root: "/mnt/sample-pool/naim/storage/voice",
    path: "/mnt/sample-pool/naim/storage/voice/qwen3-tts/ru/female-production-model-with-long-path",
    format: "tts/qwen3-tts",
    kind: "directory",
    quantization: "base",
    size_bytes: 2_400_000_000,
    status: "completed",
    deletable: false,
  },
];

const modelLibraryStressJobs = [
  {
    id: "download-qwen3-long-safetensors-bundle",
    job_kind: "download",
    model_id: "Qwen/Qwen3.6-235B-A22B-extremely-long-source-bundle",
    status: "running",
    transport: "http",
    phase: "acquiring-model",
    target_root: "/mnt/sample-pool/naim/storage/safetensors",
    target_subdir: "Qwen/Qwen3.6-235B-A22B/revision/main/with/a/very/deep/subdirectory",
    detected_source_format: "safetensors",
    desired_output_format: "source",
    bytes_done: 42_000_000_000,
    bytes_total: 168_000_000_000,
    current_item:
      "model-00021-of-00096.safetensors?download=true&etag=long-cache-key-used-by-huggingface",
    can_stop: true,
  },
  {
    id: "quantize-qwen-base-q4",
    job_kind: "quantization",
    model_id: "Qwen/Qwen3.6-35B-A3B",
    status: "running",
    phase: "quantizing",
    current_item:
      "/mnt/sample-pool/naim/storage/gguf/Qwen/Qwen3.6-35B-A3B/base/Qwen3.6-35B-A3B-base-00001-of-00001.gguf",
    bytes_done: 12_000_000_000,
    bytes_total: 72_400_000_000,
  },
  {
    id: "failed-download-with-long-error-message",
    job_kind: "download",
    model_id: "Broken/Model-With-Long-Error",
    status: "failed",
    phase: "failed",
    target_root: "/mnt/sample-pool/naim/storage/safetensors",
    error_message:
      "HTTP 403 while fetching shard with a long signed URL. Check token permissions and retry from the storage node.",
    can_delete: true,
  },
];

const hostdHosts = [
  {
    node_name: "buildhost",
    session_state: "connected",
    derived_role: "compute",
    role_eligible: true,
    storage_role_eligible: true,
    capacity_summary: {
      gpu_count: 4,
      storage_free_bytes: 250_000_000_000,
      storage_root: "/naim/storage",
      storage_total_bytes: 1_388_000_000_000,
      total_memory_bytes: 269_960_683_520,
    },
    lan_peers: [
      {
        peer_node_name: "store01",
        peer_endpoint: "http://10.101.21.252:29999",
        tcp_reachable: true,
        seen_udp: true,
        rtt_ms: 1,
      },
    ],
  },
  {
    node_name: "store01",
    session_state: "connected",
    derived_role: "storage",
    role_eligible: true,
    storage_role_eligible: true,
    capacity_summary: {
      gpu_count: 0,
      storage_free_bytes: 17_000_000_000_000,
      storage_root: "/naim/storage",
      storage_total_bytes: 18_927_043_346_432,
      total_memory_bytes: 64_891_473_920,
    },
    lan_peers: [
      {
        peer_node_name: "buildhost",
        peer_endpoint: "http://10.101.21.13:29999",
        tcp_reachable: true,
        seen_udp: true,
        rtt_ms: 1,
      },
    ],
  },
];

const skillsFactoryPayload = {
  groups: [],
  skills: [
    { id: "lt-demoapp-demoexchange-auth-session", name: "DemoExchange auth session", group_path: "lt-demoapp/demoexchange/auth", kind: "instructions", current_version: 1, review_status: "approved", plane_names: [] },
    { id: "lt-demoapp-demoexchange-account-balances", name: "DemoExchange account balances", group_path: "lt-demoapp/demoexchange/account", kind: "instructions", current_version: 1, review_status: "approved", plane_names: [] },
    { id: "lt-demoapp-demoexchange-market-data", name: "DemoExchange market data", group_path: "lt-demoapp/demoexchange/market-data", kind: "instructions", current_version: 1, review_status: "approved", plane_names: [] },
    { id: "lt-demoapp-demoexchange-market-exchange", name: "DemoExchange market exchange", group_path: "lt-demoapp/demoexchange/spot", kind: "instructions", current_version: 1, review_status: "approved", plane_names: [] },
    { id: "lt-demoapp-demoexchange-copy-trading-discovery", name: "DemoExchange copy trading discovery", group_path: "lt-demoapp/demoexchange/copy-trading", kind: "instructions", current_version: 1, review_status: "approved", plane_names: [] },
    { id: "lt-demoapp-demoexchange-copy-trading-actions", name: "DemoExchange copy trading actions", group_path: "lt-demoapp/demoexchange/copy-trading", kind: "instructions", current_version: 1, review_status: "approved", plane_names: [] },
    { id: "lt-demoapp-demoexchange-spot-order-clarification", name: "DemoExchange spot order clarification", group_path: "lt-demoapp/demoexchange/spot", kind: "instructions", current_version: 1, review_status: "approved", plane_names: [] },
    { id: "lt-demoapp-demoexchange-user-streams", name: "DemoExchange user streams", group_path: "lt-demoapp/demoexchange/streams", kind: "instructions", current_version: 1, review_status: "approved", plane_names: [] },
    { id: "lt-demoapp-market-overview-report", name: "Market overview report", group_path: "lt-demoapp/market", kind: "instructions", current_version: 1, review_status: "approved", plane_names: [] },
    { id: "lt-demoapp-market-asset-report", name: "Asset market report", group_path: "lt-demoapp/market", kind: "instructions", current_version: 1, review_status: "approved", plane_names: [] },
    { id: "lt-demoapp-market-forecast", name: "Asset market forecast", group_path: "lt-demoapp/market", kind: "instructions", current_version: 1, review_status: "approved", plane_names: [] },
    { id: "lt-demoapp-market-source-mix", name: "Asset source mix", group_path: "lt-demoapp/market", kind: "instructions", current_version: 1, review_status: "approved", plane_names: [] },
    {
      id: "lt-demoapp-demoexchange-account-balances-with-extra-long-regression-suffix",
      name: "DemoExchange account balances",
      group_path: "demoexchange/account",
      kind: "program",
      current_version: 2,
      review_status: "approved",
      blocked_reason: "parent table-read v1 is revoked",
      plane_names: [],
    },
    {
      id: "lt-demoapp-market-overview-report-with-extra-long-regression-suffix",
      name: "Market overview report",
      group_path: "demoexchange/market",
      kind: "instructions",
      current_version: 0,
      review_status: "",
      plane_names: [],
    },
  ],
};

const knowledgeGraphNodes = [
  { knowledge_id: "kv:alpha", title: "Architecture Alpha", type: "architecture" },
  { knowledge_id: "kv:beta", title: "Controller Beta", type: "controller" },
  { knowledge_id: "kv:gamma", title: "Worker Gamma", type: "worker" },
  { knowledge_id: "kv:delta", title: "Inference Delta", type: "infer" },
  { knowledge_id: "kv:epsilon", title: "Web UI Epsilon", type: "webui" },
].map((node) => ({ ...node, block_id: node.knowledge_id, degree_complete: true }));

const knowledgeGraphEdges = [
  { from_knowledge_id: "kv:alpha", to_knowledge_id: "kv:beta", relation: "describes" },
  { from_knowledge_id: "kv:beta", to_knowledge_id: "kv:gamma", relation: "controls" },
  { from_knowledge_id: "kv:gamma", to_knowledge_id: "kv:delta", relation: "runs" },
  { from_knowledge_id: "kv:delta", to_knowledge_id: "kv:epsilon", relation: "reports" },
].map((edge, index) => ({
  relation_id: `relation-${index}`,
  from_block_id: edge.from_knowledge_id,
  to_block_id: edge.to_knowledge_id,
  type: edge.relation,
  directed: true,
}));

async function mockApi(page, overrides = {}) {
  const modelLibraryPayload = overrides.modelLibrary || {
    items: [modelLibraryItem],
    roots: [],
    nodes: ["store01"],
    jobs: [],
  };
  await page.route("**/api/v1/**", async (route) => {
    const request = route.request();
    const url = new URL(request.url());
    const path = url.pathname;
    const json = (payload) =>
      route.fulfill({
        status: 200,
        contentType: "application/json",
        body: JSON.stringify(payload),
      });
    if (path.endsWith("/mcp/catalog")) return json({ modules: { system: "System and nodes", planes: "Planes" }, owner_user_id: 1, owner_role: "admin" });
    if (path.endsWith("/mcp/keys")) return json({ keys: [] });

    if (path === "/api/v1/events/stream" || path === "/api/v1/live/stream") {
      return route.fulfill({
        status: 200,
        contentType: "text/event-stream",
        body: "",
      });
    }
    if (path === "/api/v1/auth/state") {
      return json({
        authenticated: true,
        setup_required: false,
        user: { username: "operator", role: "admin" },
      });
    }
    if (path === "/api/v1/auth/ssh-keys" || path === "/api/v1/auth/invites") {
      return json({ items: [] });
    }
    if (overrides.handle) {
      const handled = overrides.handle(route, path, json);
      if (handled !== undefined) return handled;
    }
    const planeEditor = planeEditorPayload(path, new URL(route.request().url()).searchParams);
    if (planeEditor) return json(planeEditor);
    if (path === "/api/v1/plane-editor/validation") {
      return json({ status: "ok", valid: true, errors: [], warnings: [] });
    }
    if (path === "/api/v1/planes") {
      return json({ items: overrides.planes || [] });
    }
    if (path === "/api/v1/dashboard") {
      return json({
        plane: { total: 0 },
        runtime: { ready_nodes: 0 },
        rollout: { total_actions: 0 },
        alerts: { total: 0 },
        peer_links: {
          items: [
            {
              observer_node_name: "buildhost",
              peer_node_name: "store01",
              state: "direct",
              same_lan: true,
              peer_endpoint: "http://10.101.21.252:29999",
            },
            {
              observer_node_name: "store01",
              peer_node_name: "buildhost",
              state: "direct",
              same_lan: true,
              peer_endpoint: "http://10.101.21.13:29999",
            },
          ],
          summary: { total: 2, direct: 2, partial: 0, stale: 0 },
        },
      });
    }
    if (path === "/api/v1/host-observations") {
      return json({
        observations: [
          {
            node_name: "buildhost",
            status: "idle",
            heartbeat_at: "2026-05-06 07:20:00",
            runtime_status: { available: true, runtime: { runtime_phase: "running" } },
            telemetry_last_frame_age_ms: 0,
            telemetry_controller_ingest_delay_ms: 0,
            telemetry_latency_total_ms: 0,
            telemetry_browser_parse_ms: 0,
            cpu_telemetry: {
              summary: {
                total_memory_bytes: 269_960_683_520,
                used_memory_bytes: 80_000_000_000,
              },
            },
            gpu_telemetry: {
              summary: {
                device_count: 4,
                total_vram_mb: 391_548,
                used_vram_mb: 78_218,
              },
            },
          },
          {
            node_name: "store01",
            status: "idle",
            heartbeat_at: "2026-05-06 07:20:00",
            runtime_status: { available: false, runtime: null },
            cpu_telemetry: {
              summary: {
                total_memory_bytes: 64_891_473_920,
                used_memory_bytes: 4_900_000_000,
              },
            },
            gpu_telemetry: { summary: { device_count: 0 } },
          },
        ],
      });
    }
    if (path === "/api/v1/hostd/hosts") {
      return json({ items: hostdHosts });
    }
    if (path === "/api/v1/hostd/peer-links") {
      return json({
        items: [
          {
            observer_node_name: "buildhost",
            peer_node_name: "store01",
            state: "direct",
            same_lan: true,
            peer_endpoint: "http://10.101.21.252:29999",
          },
          {
            observer_node_name: "store01",
            peer_node_name: "buildhost",
            state: "direct",
            same_lan: true,
            peer_endpoint: "http://10.101.21.13:29999",
          },
        ],
      });
    }
    if (path === "/api/v1/model-library" || path === "/api/v1/model-library/jobs") {
      return json(modelLibraryPayload);
    }
    if (path === "/api/v1/skills-factory") {
      return json(skillsFactoryPayload);
    }
    if (path === "/api/v1/knowledge-vault/search") {
      return json({ results: overrides.knowledgeGraphNodes || knowledgeGraphNodes });
    }
    if (["/api/v1/knowledge-vault/graph-overview", "/api/v1/knowledge-vault/graph-neighborhood"].includes(path)) {
      return json({
        nodes: overrides.knowledgeGraphNodes || knowledgeGraphNodes,
        edges: overrides.knowledgeGraphEdges || knowledgeGraphEdges,
        vault_id: "fixture", snapshot_id: "fixture:1", partial: false,
        warnings: [],
      });
    }
    if (path === "/api/v1/knowledge-vault/graph-activity") return json({ stream_id: "fixture", next_sequence: 0, events: [], gap: false });
    if (
      path === "/api/v1/telemetry/snapshot" ||
      path === "/api/v1/knowledge-vault/status"
    ) {
      return json({ items: [], nodes: [] });
    }
    return json({});
  });
}

async function openNewPlaneEditor(page, viewport) {
  await page.setViewportSize(viewport);
  await mockApi(page);
  await page.goto("/");
  const newPlaneButton = page.getByRole("button", { name: "New plane" }).first();
  await expect(newPlaneButton).toBeVisible();
  await newPlaneButton.click();
  await expect(page).toHaveURL(/\/planes\/new$/);
  await expect(page.getByRole("heading", { name: "New plane", exact: true })).toBeVisible();
}

async function openEditorStep(page, label) {
  const steps = page.getByRole("navigation", { name: "Plane editor steps" });
  await steps.getByRole("button", { name: label, exact: true }).click();
  await expect(steps.getByRole("button", { name: label, exact: true })).toHaveAttribute("aria-current", "step");
}

async function expectNoHorizontalOverflow(page) {
  const overflow = await page.evaluate(() => {
    const doc = document.documentElement;
    const modal = document.querySelector(".plane-editor-page");
    return {
      documentOverflow: doc.scrollWidth - window.innerWidth,
      modalOverflow: modal ? modal.scrollWidth - modal.clientWidth : 0,
    };
  });
  expect(overflow.documentOverflow).toBeLessThanOrEqual(1);
  expect(overflow.modalOverflow).toBeLessThanOrEqual(1);
}

async function expectNoPageHorizontalOverflow(page) {
  const overflow = await page.evaluate(() => {
    const doc = document.documentElement;
    const body = document.body;
    return {
      documentOverflow: doc.scrollWidth - window.innerWidth,
      bodyOverflow: body.scrollWidth - window.innerWidth,
    };
  });
  expect(overflow.documentOverflow).toBeLessThanOrEqual(1);
  expect(overflow.bodyOverflow).toBeLessThanOrEqual(1);
}

async function expectNoCollapsedPlaneFields(page) {
  const collapsed = await page.evaluate(() => {
    const selectors = [
      ".plane-form-grid > .field-label",
      ".plane-fields > .plane-field",
      ".model-library-picker-row > strong",
      ".model-library-picker-row > span:not(.tag)",
    ];
    return selectors.flatMap((selector) =>
      [...document.querySelectorAll(selector)]
        .filter((element) => {
          const rect = element.getBoundingClientRect();
          return rect.width > 0 && rect.width < 96;
        })
        .map((element) => ({
          selector,
          text: element.textContent.trim().slice(0, 80),
          width: element.getBoundingClientRect().width,
        })),
    );
  });
  expect(collapsed).toEqual([]);
}

async function expectNoCollapsedModelLibraryControls(page) {
  const collapsed = await page.evaluate(() => {
    const selectors = [
      ".models-page-panel .tab-button",
      ".models-page-panel .ghost-button",
      ".models-page-panel .text-input",
      ".models-page-panel .list-card",
      ".models-page-panel .tag",
    ];
    return selectors.flatMap((selector) =>
      [...document.querySelectorAll(selector)]
        .filter((element) => {
          const rect = element.getBoundingClientRect();
          const text = element.textContent.trim();
          return text && rect.width > 0 && rect.width < 42;
        })
        .map((element) => ({
          selector,
          text: element.textContent.trim().slice(0, 80),
          width: element.getBoundingClientRect().width,
        })),
    );
  });
  expect(collapsed).toEqual([]);
}

async function expectKnowledgeGraphCanvasVisible(page, screenshotPath) {
  const canvas = page.locator(".knowledge-vault-graph-panel canvas").first();
  const fallback = page.getByTestId("knowledge-graph-fallback").first();
  await expect(canvas.or(fallback)).toBeVisible();
  if (await fallback.isVisible()) {
    await expect(fallback).toContainText("record list");
    return;
  }
  await page.waitForTimeout(500);
  if (screenshotPath) {
    await canvas.screenshot({ path: screenshotPath });
  }
  const stats = await canvas.evaluate((element) => new Promise((resolve) => {
    // Orbit redraws on demand. Read the WebGL buffer before this frame is presented.
    element.dispatchEvent(new WheelEvent("wheel", { deltaY: 1, bubbles: true, cancelable: true }));
    requestAnimationFrame(() => {
      const gl = element.getContext("webgl2") || element.getContext("webgl");
      if (!gl) {
        resolve({ width: element.width, height: element.height, litPixels: 0, uniqueColors: 0 });
        return;
      }
      const width = element.width;
      const height = element.height;
      const pixels = new Uint8Array(width * height * 4);
      gl.readPixels(0, 0, width, height, gl.RGBA, gl.UNSIGNED_BYTE, pixels);
      let litPixels = 0;
      const colors = new Set();
      for (let index = 0; index < pixels.length; index += 4) {
        const red = pixels[index];
        const green = pixels[index + 1];
        const blue = pixels[index + 2];
        if (red + green + blue > 80) {
          litPixels += 1;
          if (colors.size < 256) {
            colors.add(`${red}:${green}:${blue}`);
          }
        }
      }
      const panel = element.closest(".knowledge-vault-graph-panel");
      const canvasRect = element.getBoundingClientRect();
      const panelRect = panel?.getBoundingClientRect();
      resolve({
        width,
        height,
        litPixels,
        uniqueColors: colors.size,
        cssWidth: canvasRect.width,
        cssHeight: canvasRect.height,
        panelHeight: panelRect?.height || 0,
        viewportWidth: window.innerWidth,
      });
    });
  }));

  expect(stats.width).toBeGreaterThan(100);
  expect(stats.height).toBeGreaterThan(100);
  expect(stats.cssWidth).toBeLessThanOrEqual(stats.viewportWidth);
  expect(stats.panelHeight).toBeGreaterThanOrEqual(320);
  expect(stats.panelHeight).toBeGreaterThanOrEqual(stats.cssHeight);
  expect(stats.cssHeight).toBeLessThanOrEqual(700);
  expect(stats.litPixels).toBeGreaterThan(100);
  expect(stats.uniqueColors).toBeGreaterThan(3);
}

const viewports = [
  { width: 1440, height: 900 },
  { width: 1280, height: 800 },
  { width: 1024, height: 768 },
  { width: 768, height: 900 },
  { width: 390, height: 844 },
];

const mainPageSmokeCases = [
  ["/", "Fleet overview"],
  ["/planes", "Plane registry"],
  ["/models", "Model Library"],
  ["/models/add", "Add model"],
  ["/nodes", "Naim nodes"],
  ["/nodes/diagnostics", "Node diagnostics"],
  ["/knowledge", "Canonical Knowledge Vault"],
  ["/skills", "Global skill catalog"],
  ["/access", "User profile"],
  ["/settings/training", "Executors and access"],
];

test("nodes page renders host roles, capacity, LAN peers, and node overview", async ({ page }) => {
  const pageErrors = [];
  page.on("pageerror", (error) => pageErrors.push(error.message));
  await page.setViewportSize({ width: 1440, height: 1000 });
  await mockApi(page);
  await page.goto("/nodes/diagnostics");

  await expect(page.getByRole("heading", { name: "LAN peer links" })).toBeVisible();
  await expect(page.getByText("2 direct / 0 partial / 0 stale")).toBeVisible();
  await page.getByRole("navigation", { name: "Nodes sections" }).getByRole("link", { name: "Nodes", exact: true }).click();
  await expect(page.getByRole("heading", { name: "Naim nodes" })).toBeVisible();

  const hpcCard = page.locator(".node-card").filter({ hasText: "buildhost" }).first();
  await expect(hpcCard.locator(".role-badges .tag", { hasText: "compute" })).toBeVisible();
  await expect(hpcCard.getByText("GPU count")).toBeVisible();
  await expect(hpcCard.getByText("LAN peers")).toBeVisible();
  await expect(hpcCard.getByText("1/1 direct")).toBeVisible();

  const storageCard = page.locator(".node-card").filter({ hasText: "store01" }).first();
  await expect(storageCard.locator(".role-badges .tag", { hasText: "storage" })).toBeVisible();
  await expect(storageCard).toContainText(/1[5-7] TB free/);

  await capturePrism(page, "fleet-populated");
  await hpcCard.getByRole("button", { name: /open node overview/i }).click();
  const overviewDialog = page.getByRole("dialog", { name: /node overview buildhost/i });
  await expect(overviewDialog).toBeVisible();
  await expect(page).toHaveURL(/\/nodes\/buildhost$/);
  await expect(overviewDialog.getByText("Runtime", { exact: true })).toBeVisible();
  await expect(overviewDialog.getByText("running", { exact: true })).toBeVisible();
  await expect(overviewDialog.getByText("0 ms", { exact: true }).first()).toBeVisible();
  await expect(overviewDialog.getByText("0.0 ms", { exact: true })).toBeVisible();
  await capturePrism(page, "node-overview");
  expect(pageErrors).toEqual([]);
});

for (const viewport of viewports) {
  test(`new plane editor remains readable at ${viewport.width}x${viewport.height}`, async ({
    page,
  }) => {
    await openNewPlaneEditor(page, viewport);
    await expectNoHorizontalOverflow(page);
    await expectNoCollapsedPlaneFields(page);

    await capturePrism(page, "plane-editor");
    for (const step of ["Model and engine", "Features", "Advanced"]) {
      await openEditorStep(page, step);
      for (const more of await page.locator(".plane-more > summary").all()) await more.click();
      await expectNoHorizontalOverflow(page);
      await expectNoCollapsedPlaneFields(page);
    }
    await page.getByText("Generated JSON", { exact: true }).click();
    await expect(page.locator("#plane-editor-json")).toBeVisible();
    await expect(page.getByRole("button", { name: "Create plane" })).toBeVisible();
    await expect(page.getByRole("button", { name: "Cancel" })).toBeVisible();
  });
}

for (const viewport of [
  { width: 1440, height: 900 },
  { width: 390, height: 844 },
]) {
  test(`knowledge vault graph renders visible 3D records or an accessible fallback at ${viewport.width}x${viewport.height}`, async ({
    page,
  }, testInfo) => {
    await page.setViewportSize(viewport);
    await mockApi(page);
    await page.goto("/knowledge");

    await expect(page.getByRole("heading", { name: "Canonical Knowledge Vault" })).toBeVisible();
    const loadedRecordsCard = page.locator(".knowledge-vault-overview-grid .summary-card").filter({
      hasText: "Loaded records",
    });
    await expect(loadedRecordsCard).toBeVisible();
    await expect(loadedRecordsCard.locator("strong")).toHaveText("5");
    await expectKnowledgeGraphCanvasVisible(
      page,
      testInfo.outputPath(`knowledge-vault-graph-${viewport.width}x${viewport.height}.png`),
    );
    await expectNoPageHorizontalOverflow(page);
  });
}

for (const viewport of [
  { width: 1024, height: 768 },
  { width: 390, height: 844 },
]) {
  test(`main operator sections avoid horizontal overflow at ${viewport.width}x${viewport.height}`, async ({
    page,
  }) => {
    await page.setViewportSize(viewport);
    await mockApi(page, {
      modelLibrary: {
        items: modelLibraryStressItems,
        roots: ["/mnt/sample-pool/naim/storage/gguf"],
        nodes: hostdHosts,
        jobs: modelLibraryStressJobs,
      },
    });

    for (const [path, heading] of mainPageSmokeCases) {
      await page.goto(path);
      await expect(page.getByRole("heading", { name: heading, exact: true })).toBeVisible();
      await expectNoPageHorizontalOverflow(page);
    }
  });
}

for (const viewport of viewports) {
  test(`model library remains usable at ${viewport.width}x${viewport.height}`, async ({
    page,
  }) => {
    await page.setViewportSize(viewport);
    await mockApi(page, {
      modelLibrary: {
        items: modelLibraryStressItems,
        roots: ["/mnt/sample-pool/naim/storage/gguf"],
        nodes: hostdHosts,
        jobs: modelLibraryStressJobs,
      },
    });
    await page.goto("/models");

    await expect(page.getByRole("heading", { name: "Model Library" })).toBeVisible();
    await expect(page.getByText("Loaded 4 of 4")).toBeVisible();
    await expect(page.getByText("Qwen3.6-35B-A3B base GGUF")).toBeVisible();
    await expect(page.getByText("Qwen3-TTS Russian Female Production Voice")).toBeVisible();
    await expectNoPageHorizontalOverflow(page);
    await expectNoCollapsedModelLibraryControls(page);

    await capturePrism(page, "library-populated");
    await page.getByRole("tab", { name: /Quantization/i }).click();
    await expect(page.getByRole("heading", { name: "Model artifacts" })).toBeVisible();
    await expect(page.getByText("Create FP8 scales")).toBeVisible();
    await expect(page.getByText("quantizing")).toBeVisible();
    await page.getByRole("button", { name: "Quantize" }).first().click();
    await expect(page.getByRole("dialog", { name: /Qwen3.6-35B-A3B/ })).toBeVisible();
    await expectNoPageHorizontalOverflow(page);
    await capturePrism(page, "quantize-dialog");
    await page.getByRole("button", { name: "Cancel" }).click();

    await page.getByRole("tab", { name: /Downloads/i }).click();
    await expect(page.getByRole("heading", { name: "Download jobs" })).toBeVisible();
    await expect(page.getByText(/39 GB \/ 156 GB/)).toBeVisible();
    await expect(page.getByText("HTTP with resume", { exact: true })).toBeVisible();
    await capturePrism(page, "downloads");
    await expect(page.getByText("HTTP 403 while fetching shard")).toBeVisible();
    await page.getByRole("link", { name: "Add model", exact: true }).click();
    await expect(page.getByRole("heading", { name: "Add model", exact: true })).toBeVisible();
    await expect(page.getByLabel("Storage node")).toBeVisible();
    await expectNoPageHorizontalOverflow(page);
    await expectNoCollapsedModelLibraryControls(page);
  });
}

for (const viewport of [{ width: 1440, height: 900 }, { width: 390, height: 844 }]) {
  test(`response features remain independent at ${viewport.width}px`, async ({ page }) => {
    await openNewPlaneEditor(page, viewport);
    await openEditorStep(page, "Features");
    const feature = (name) => page.getByRole("checkbox", { name, exact: true });
    const streaming = feature("Response streaming enabled");
    const actions = feature("Action explanations enabled");
    const thinking = feature("Thinking enabled");
    const summaries = feature("Reasoning summaries enabled");
    await expect(streaming).toBeChecked();
    for (const checkbox of [actions, thinking, summaries]) {
      await expect(checkbox).not.toBeChecked();
    }
    await expect(actions).toHaveAccessibleDescription(/Needs response_protocol public-v1/);

    await streaming.focus();
    await page.keyboard.press("Space");
    await expect(streaming).not.toBeChecked();
    await actions.focus();
    await page.keyboard.press("Space");
    await expect(actions).toBeChecked();
    await summaries.check();
    await expect(thinking).not.toBeChecked();
    await planeField(page, "interaction.response_protocol").selectOption({ label: "public-v1" });

    // A public response needs an attached Skill.
    const responseSkill = planeField(page, "interaction.response_skill_id");
    await expect(responseSkill.locator("option")).toHaveCount(1);
    await page.getByRole("switch", { name: "Skills", exact: true }).check();
    await page.getByRole("checkbox", { name: "Attach lt-demoapp-market-overview-report", exact: true }).check();
    await responseSkill.selectOption({ index: 1 });
    await thinking.check();

    await openEditorStep(page, "Model and engine");
    await planeField(page, "runtime.engine").selectOption({ label: "vllm" });
    await planeField(page, "runtime.reasoning_parser").fill("configured-parser");
    await expectNoHorizontalOverflow(page);

    const state = await generatedPlane(page);
    expect(state.interaction).toMatchObject({
      response_streaming_enabled: false,
      action_explanations_enabled: true,
      thinking_enabled: true,
      reasoning_summaries_enabled: true,
      intermediate_output_enabled: false,
      response_protocol: "public-v1",
      response_skill_id: "lt-demoapp-market-overview-report",
    });
    expect(state.runtime.reasoning_parser).toBe("configured-parser");
  });
}

test("large model catalog keeps every action inside its row", async ({ page }) => {
  const inventory = process.env.NAIM_MODEL_INVENTORY
    ? JSON.parse(await (await import("node:fs/promises")).readFile(process.env.NAIM_MODEL_INVENTORY, "utf8")).items : [];
  const samples = inventory.length ? inventory : modelLibraryStressItems;
  const items = Array.from({ length: 40 }, (_, index) => ({ ...samples[index % samples.length], path: `${samples[index % samples.length].path}-${index}`, name: `${samples[index % samples.length].name} · ${index}`, referenced_by: ["maglev-production-service-on-gpu01", "speech-training-on-buildhost"] }));
  await mockApi(page, { modelLibrary: { items, roots: [], nodes: hostdHosts, jobs: [] } });
  await page.goto("/models");
  await expect(page.getByText("Loaded 24 of 40")).toBeVisible();
  const list = page.locator(".models-catalog-panel .model-library-list");
  if (process.env.NAIM_CATALOG_BEFORE) await page.screenshot({path:process.env.NAIM_CATALOG_BEFORE});
  const problems = await list.evaluate(list => [...list.querySelectorAll(".list-card")].flatMap((card,index,all) => {
    const box=card.getBoundingClientRect(); const buttons=[...card.querySelectorAll("button")];
    const issues=buttons.filter(button=>button.getBoundingClientRect().bottom>box.bottom+1).map(()=>`row ${index}: action outside card`);
    if (all[index+1] && all[index+1].getBoundingClientRect().top<box.bottom+10) issues.push(`row ${index}: next row overlaps`);
    return issues;
  }));
  expect(problems).toEqual([]);
  for (const index of [0, 12, 23]) {
    const action=list.locator(".list-card").nth(index).getByRole("button").first();
    await action.scrollIntoViewIfNeeded();
    await expect(action).toBeVisible();
  }
  await list.evaluate(list => { list.scrollTop = 0; });
  // Above 1200 px the sticky rail stays in view and starts level with the page.
  if (page.viewportSize().width > 1200) {
    const railTop = () => page.evaluate(() => [".side-menu", ".page-column"].map((selector) => document.querySelector(selector).getBoundingClientRect().top));
    const [scrolledRail] = await railTop();
    expect(scrolledRail).toBeGreaterThanOrEqual(0);
    await page.evaluate(() => window.scrollTo(0, 0));
    const [rail, content] = await railTop();
    expect(Math.abs(rail - content)).toBeLessThanOrEqual(1);
  }
  await capturePrism(page,"catalog-40-models");
});

test("model catalog starts with one page on a slow computer", async ({ page }) => {
  // A slow observe() makes React stop and continue in a later task. Then the
  // browser reports the end of the list before the next render.
  await page.addInitScript(() => {
    window.IntersectionObserver = class extends window.IntersectionObserver {
      observe(target) {
        super.observe(target);
        const start = performance.now();
        while (performance.now() - start < 20);
      }
    };
    window.MessageChannel = class {
      constructor() {
        this.port1 = {};
        this.port2 = { postMessage: () => setTimeout(() => this.port1.onmessage?.({}), 60) };
      }
    };
  });
  const items = Array.from({ length: 40 }, (_, index) => ({ ...modelLibraryStressItems[0], path: `/models/${index}`, name: `model ${index}` }));
  await mockApi(page, { modelLibrary: { items, roots: [], nodes: hostdHosts, jobs: [] } });
  await page.goto("/models");
  const rows = page.locator(".models-catalog-panel .list-card");
  await expect(rows.first()).toBeVisible();
  await expect(page.getByText("Loaded 24 of 40")).toBeVisible();
  await expect(rows).toHaveCount(24);
  await page.getByRole("button", { name: "Load more", exact: true }).click();
  await expect(page.getByText("Loaded 40 of 40")).toBeVisible();
});

const alphaPlane = { name: "alpha", state: "stopped", plane_mode: "llm", generation: 2, applied_generation: 2 };
const alphaDetail = {
  name: "alpha",
  plane_name: "alpha",
  state: "stopped",
  desired_state_v2: { version: 2, plane_name: "alpha", plane_mode: "llm" },
};

function alphaRoutes(route, path, json) {
  if (path === "/api/v1/planes/alpha") return json(alphaDetail);
  return undefined;
}

test("plane detail has its own URL and unknown planes show a clear state", async ({ page }) => {
  await page.setViewportSize({ width: 1440, height: 900 });
  await mockApi(page, { planes: [alphaPlane], handle: alphaRoutes });
  await page.goto("/planes");
  await page.getByRole("button", { name: /^plane alpha/ }).click();
  await expect(page).toHaveURL(/\/planes\/alpha$/);
  await expect(page.getByRole("heading", { name: "alpha", exact: true })).toBeVisible();
  await expect(page.getByRole("dialog")).toHaveCount(0);
  await page.getByRole("link", { name: "All planes", exact: true }).click();
  await expect(page).toHaveURL(/\/planes$/);
  await page.goto("/planes/missing");
  await expect(page.getByText("Plane not found")).toBeVisible();
});

test("plane editor moves through steps and the model action opens the model step", async ({ page }) => {
  await page.setViewportSize({ width: 1280, height: 800 });
  await mockApi(page, { planes: [alphaPlane], handle: alphaRoutes });
  await page.goto("/planes");
  await page.getByRole("button", { name: "Change model or engine of plane alpha", exact: true }).click();
  await expect(page).toHaveURL(/\/planes\/alpha\/edit\?step=model$/);
  await expect(page.getByRole("heading", { name: "Edit plane alpha", exact: true })).toBeVisible();
  await expect(page.getByRole("button", { name: "Model and engine", exact: true })).toHaveAttribute("aria-current", "step");
  await expect(planeField(page, "runtime.engine")).toBeVisible();
  await page.getByRole("button", { name: "Next", exact: true }).click();
  await expect(page).toHaveURL(/step=features/);
  await expect(page.getByRole("switch", { name: "Skills", exact: true })).toBeVisible();
  await page.getByRole("button", { name: "Back", exact: true }).click();
  await page.getByRole("button", { name: "Back", exact: true }).click();
  await expect(page).toHaveURL(/step=basics/);
  await expect(page.getByRole("button", { name: "Back", exact: true })).toHaveCount(0);
  await page.getByRole("button", { name: "Cancel", exact: true }).click();
  await expect(page).toHaveURL(/\/planes\/alpha$/);
});

test("a library model opens the plane editor with the model selected", async ({ page }) => {
  await page.setViewportSize({ width: 1440, height: 900 });
  await mockApi(page, { planes: [alphaPlane], handle: alphaRoutes });
  await page.goto("/models");
  const card = page.locator(".models-catalog-panel .list-card").first();
  await card.getByRole("button", { name: "Use in plane", exact: true }).click();
  await card.getByRole("combobox").selectOption("");
  await card.getByRole("button", { name: "Open editor", exact: true }).click();
  await expect(page).toHaveURL(/\/planes\/new\?step=model&model=/);
  await expect(page.getByRole("button", { name: "Model and engine", exact: true })).toHaveAttribute("aria-current", "step");
  await page.getByRole("button", { name: "Advanced", exact: true }).click();
  await page.getByText("Generated JSON", { exact: true }).click();
  await expect(page.locator("#plane-editor-json")).toContainText(LONG_SOURCE_PATH);
});

test("Add model checks a repository and queues the selected quantization", async ({ page }) => {
  await page.setViewportSize({ width: 1280, height: 900 });
  let queued = null;
  // The browser does not ask Hugging Face: the controller does.
  const hubRequests = [];
  await page.route("https://huggingface.co/**", (route) => { hubRequests.push(route.request().url()); return route.abort(); });
  const inspections = [];
  await mockApi(page, {
    modelLibrary: {
      items: [modelLibraryItem],
      roots: [],
      nodes: [
        { node_name: "store01", role_eligible: true, registration_state: "registered", session_state: "connected", storage_root: "/naim/storage" },
        { node_name: "storage2", role_eligible: true, registration_state: "registered", session_state: "connected", storage_root: "/naim/archive" },
      ],
      jobs: [],
    },
    handle: (route, path, json) => {
      if (path === "/api/v1/model-library/inspection" && route.request().method() === "POST") {
        const body = route.request().postDataJSON();
        inspections.push(body);
        if (body.source_repo === "fixture/Offline") {
          return route.fulfill({ status: 409, contentType: "application/json", body: JSON.stringify({ status: "huggingface_unavailable", message: "Hugging Face answered 503" }) });
        }
        const found = body.source_repo === "fixture/Fixture-8B-GGUF";
        const variant = (quantization, size_bytes) => {
          const file = `Fixture-8B-${quantization}.gguf`;
          return {
            name: file, quantization, files: [file], size_bytes,
            download: {
              source_urls: [`https://hub.example/${file}`], format: "gguf",
              model_id: `name-of-${quantization}`, target_subdir: `folder/${quantization}`,
            },
          };
        };
        return json({
          status: "ok", ...body, found, gated: found ? "manual" : false, private: false, sha: "",
          files: found ? [{ path: "README.md", size_bytes: 10 }, { path: "Fixture-8B-Q4_K_M.gguf", size_bytes: 4_900_000_000 }, { path: "Fixture-8B-Q8_0.gguf", size_bytes: 8_500_000_000 }] : [],
          variants: found ? [variant("Q4_K_M", 4_900_000_000), variant("Q8_0", 8_500_000_000)] : [],
          ...(found ? { download: { source_repo: body.source_repo, format: "model-directory", model_id: "whole", target_subdir: "folder" } } : {}),
        });
      }
      if (path === "/api/v1/model-library/download" && route.request().method() === "POST") {
        queued = route.request().postDataJSON();
        return json({ job: { id: "job-1" } });
      }
      return undefined;
    },
  });
  await page.goto("/models");
  await page.getByRole("link", { name: "Add model", exact: true }).click();
  const repository = page.getByRole("textbox", { name: "Hugging Face repository" });
  const queue = page.getByRole("button", { name: "Queue download", exact: true });
  await repository.fill("fixture/Offline");
  await expect(page.getByText("Could not check the repository: Hugging Face answered 503. You can still queue the download.")).toBeVisible();
  await expect(queue).toBeEnabled();
  await capturePrism(page, "add-model-unavailable");
  await repository.fill("fixture/None");
  await expect(page.getByRole("alert").filter({ hasText: "no public model with this name" })).toBeVisible();
  await expect(queue).toBeDisabled();
  await capturePrism(page, "add-model-not-found");
  await repository.fill("https://huggingface.co/fixture/Fixture-8B-GGUF");
  await expect(page.getByText(/Gated repository/)).toBeVisible();
  await expect(page.getByLabel("Model id")).toHaveValue("whole");
  await capturePrism(page, "add-model");
  // The names of the repository before do not stay until the next answer.
  await page.clock.install();
  await page.clock.pauseAt(Date.now() + 60_000);
  await repository.fill("fixture/Offline");
  await expect(page.getByLabel("Model id")).toHaveValue("");
  await repository.fill("fixture/Fixture-8B-GGUF");
  await page.clock.resume();
  await expect(page.getByLabel("Model id")).toHaveValue("whole");
  await page.getByRole("radio", { name: /Q4_K_M/ }).check();
  await expect(page.getByLabel("Model id")).toHaveValue("name-of-Q4_K_M");
  await expect(page.getByLabel("Folder in the Model Library")).toHaveValue("folder/Q4_K_M");
  // The server selects the node, until the operator selects one.
  const target = page.getByLabel("Storage node");
  await expect(target.locator("option:checked")).toHaveText("Automatic (NAIM selects the node)");
  await capturePrism(page, "add-model-target");
  await page.setViewportSize({ width: 390, height: 844 });
  await expectNoHorizontalOverflow(page);
  await capturePrism(page, "add-model-target");
  await page.setViewportSize({ width: 1280, height: 900 });
  await target.selectOption({ label: "Manual target root" });
  await expect(queue).toBeDisabled();
  await page.getByLabel("Target root").fill("/models");
  await expect(queue).toBeEnabled();
  await target.selectOption({ index: 0 });
  await expect(page.getByLabel("Download method")).toHaveValue("xet");
  await page.getByLabel("Download method").selectOption("http");
  await expect(page.getByText(/continues a stopped download from the partial file/)).toBeVisible();
  await capturePrism(page, "add-model-http-transport");
  await page.getByRole("button", { name: "Queue download", exact: true }).click();
  await expect(page).toHaveURL(/\/models\?tab=downloads$/);
  expect(queued).toMatchObject({
    transport: "http",
    model_id: "name-of-Q4_K_M",
    target_subdir: "folder/Q4_K_M",
    format: "gguf",
    source_urls: ["https://hub.example/Fixture-8B-Q4_K_M.gguf"],
  });
  expect(queued).not.toHaveProperty("target_node_name");
  expect(queued).not.toHaveProperty("target_root");
  expect(inspections.at(-1)).toEqual({ source_repo: "fixture/Fixture-8B-GGUF", source_revision: "main" });
  expect(hubRequests).toEqual([]);
});

test("a failed action asks in an app dialog and reports the error in the banner", async ({ page }) => {
  await page.setViewportSize({ width: 1280, height: 800 });
  let dialogs = 0;
  page.on("dialog", (dialog) => { dialogs += 1; dialog.dismiss(); });
  await mockApi(page, {
    handle: (route, path) => {
      if (path === "/api/v1/model-library" && route.request().method() === "DELETE") {
        return route.fulfill({ status: 409, contentType: "application/json", body: JSON.stringify({ message: "Model is used by a running plane" }) });
      }
      return undefined;
    },
  });
  await page.goto("/models");
  await page.locator(".models-catalog-panel .list-card").first().getByRole("button", { name: "Delete", exact: true }).click();
  const confirmDialog = page.getByRole("dialog", { name: "Confirm action" });
  await expect(confirmDialog).toBeVisible();
  await capturePrism(page, "confirm-dialog");
  await confirmDialog.getByRole("button", { name: "Confirm", exact: true }).click();
  await expect(page.getByRole("alert").filter({ hasText: "Model is used by a running plane" })).toBeVisible();
  await capturePrism(page, "error-banner");
  await page.getByRole("button", { name: "Dismiss", exact: true }).click();
  await expect(page.getByRole("alert").filter({ hasText: "Model is used by a running plane" })).toHaveCount(0);
  expect(dialogs).toBe(0);
});

for (const result of ["completed", "failed"]) {
  test(`the models page follows the checked deletion of a training model until it is ${result}`, async ({ page }) => {
    let body = null;
    const reads = [];
    await mockApi(page, {
      handle: (route, path, json) => {
        const method = route.request().method();
        if (path === "/api/v1/model-library" && method === "DELETE") {
          body = route.request().postDataJSON();
          return route.fulfill({ status: 202, contentType: "application/json", body: JSON.stringify({
            plan_id: "plan-1", run_id: "run-1", state: "queued",
            message: "The checked deletion of the training model started." }) });
        }
        if (path === "/api/v1/model-library/deletion-status") {
          reads.push(route.request().postDataJSON());
          if (reads.length === 1) {
            return route.fulfill({ status: 502, contentType: "text/plain", body: "restart" });
          }
          return json({ plan_id: "plan-1", state: reads.length === 2 ? "queued" : result });
        }
        if (path === "/api/v1/model-library" && method === "GET" && result === "completed" && reads.length > 2) {
          return json({ items: [], roots: [], nodes: [], jobs: [] });
        }
        return undefined;
      },
    });
    await page.goto("/models");
    const card = page.locator(".models-catalog-panel .list-card").filter({ hasText: modelLibraryItem.name });
    await card.getByRole("button", { name: "Delete", exact: true }).click();
    await page.getByRole("dialog", { name: "Confirm action" }).getByRole("button", { name: "Confirm", exact: true }).click();
    await expect(page.getByText("The checked deletion of the training model started.")).toBeVisible();
    await expect(card.getByRole("button", { name: "Deleting", exact: true })).toBeDisabled();
    await expect(page.getByRole("alert")).toHaveCount(0);
    expect(body).toEqual({ path: modelLibraryItem.path });
    if (result === "completed") {
      await expect(card).toHaveCount(0, { timeout: 14000 });
      await expect(page.getByRole("alert")).toHaveCount(0);
    } else {
      await expect(page.getByRole("alert").filter({ hasText: "did not complete: failed" })).toBeVisible({ timeout: 14000 });
      await expect(card.getByRole("button", { name: "Delete", exact: true })).toBeEnabled();
    }
    expect(reads).toEqual(Array(3).fill({ plan_id: "plan-1", run_id: "run-1" }));
  });
}

const deletionJob = {
  id: "job-deletion", job_kind: "deletion", model_id: modelLibraryItem.name, path: modelLibraryItem.path,
  node_name: "", status: "queued", phase: "queued", error_message: "", deleted_paths: [], remaining_paths: [],
  can_stop: false, can_resume: false, can_delete: false, can_hide: false,
};

for (const result of ["completed", "failed"]) {
  test(`the models page follows a model deletion until it is ${result}`, async ({ page }) => {
    await page.setViewportSize({ width: 1280, height: 900 });
    let job = null;
    let jobReads = 0;
    let stopRequests = 0;
    await mockApi(page, {
      handle: (route, path, json) => {
        const method = route.request().method();
        if (path.endsWith("/jobs/stop") || path.endsWith("/jobs/resume")) stopRequests += 1;
        if (path === "/api/v1/model-library" && method === "DELETE") {
          job = { ...deletionJob };
          return route.fulfill({ status: 202, contentType: "application/json",
            body: JSON.stringify({ status: "queued", message: "The Controller deletes the model files.", path: job.path, job }) });
        }
        if (path === "/api/v1/model-library/jobs" && method === "GET" && job) {
          jobReads += 1;
          if (jobReads === 1) job = { ...job, status: "running", phase: "running" };
          if (jobReads === 3) {
            job = { ...job, status: result, phase: result, can_delete: true, can_hide: true,
              deleted_paths: [`${job.path}/config.json`],
              ...(result === "failed" ? {
                error_message: `Could not delete ${job.path}/model.safetensors: Permission denied`,
                remaining_paths: [`${job.path}/model.safetensors`],
              } : {}) };
          }
          return json({ jobs: [job] });
        }
        if (path === "/api/v1/model-library" && method === "GET" && job) {
          const items = job.status === "completed" ? [] : [modelLibraryItem];
          return json({ items, roots: [], nodes: ["store01"], jobs: [job] });
        }
        return undefined;
      },
    });
    await page.goto("/models");
    const card = page.locator(".models-catalog-panel .list-card").filter({ hasText: modelLibraryItem.name });
    await card.getByRole("button", { name: "Delete", exact: true }).click();
    await page.getByRole("dialog", { name: "Confirm action" }).getByRole("button", { name: "Confirm", exact: true }).click();
    const deletion = page.locator(".model-deletions-panel .list-card");
    await expect(card.getByRole("button", { name: "Deleting", exact: true })).toBeDisabled();
    await expect(deletion.getByRole("button", { name: "Remove record" })).toBeDisabled();
    await expect(deletion.getByRole("button", { name: /stop|resume/i })).toHaveCount(0);
    if (result === "completed") await capturePrism(page, "model-deletion-running");
    await expect(deletion.locator(".tag")).toHaveText(result);
    if (result === "completed") {
      await expect(card).toHaveCount(0);
    } else {
      await expect(page.getByRole("alert").filter({ hasText: "Permission denied" })).toBeVisible();
      await expect(card.getByRole("button", { name: "Delete", exact: true })).toBeEnabled();
      await deletion.getByText("Files that were not deleted (1)").click();
      await expect(deletion.getByText(`${modelLibraryItem.path}/model.safetensors`, { exact: true })).toBeVisible();
    }
    await capturePrism(page, `model-deletion-${result}`);
    expect(stopRequests).toBe(0);
    // A deletion is not a download.
    await page.getByRole("tab", { name: /Downloads/ }).click();
    await expect(page.getByText("No queued downloads")).toBeVisible();
  });
}

test("administrators reset node onboarding from the node page", async ({ page }) => {
  await page.setViewportSize({ width: 1440, height: 900 });
  let reset = 0;
  await mockApi(page, {
    handle: (route, path, json) => {
      if (path === "/api/v1/hostd/hosts/buildhost/reset-onboarding") {
        reset += 1;
        return json({ node_name: "buildhost", onboarding_key: "fixture-onboarding-key-not-real" });
      }
      return undefined;
    },
  });
  await page.goto("/nodes/buildhost");
  const overview = page.getByRole("dialog", { name: /node overview buildhost/i });
  await overview.getByRole("button", { name: "Reset onboarding", exact: true }).click();
  await page.getByRole("dialog", { name: "Reset onboarding of node buildhost" }).getByRole("button", { name: "Reset onboarding", exact: true }).click();
  await expect(overview.getByText("fixture-onboarding-key-not-real")).toBeVisible();
  expect(reset).toBe(1);
});

test("reasoning limits are a plane setting", async ({ page }) => {
  await openNewPlaneEditor(page, { width: 1440, height: 900 });
  await openEditorStep(page, "Features");
  const instant = planeField(page, "interaction.reasoning.instant_budget");
  await expect(instant).toHaveValue("");
  await instant.fill("128");
  await planeField(page, "interaction.reasoning.standard_budget").fill("256");
  await openEditorStep(page, "Model and engine");
  await openMoreSettings(page, "Runtime");
  await planeField(page, "runtime.reasoning_end_text").fill("I must answer now.");
  const generated = await generatedPlane(page);
  expect(generated.interaction.reasoning).toEqual({ instant_budget: 128, standard_budget: 256 });
  expect(generated.runtime.reasoning_end_text).toBe("I must answer now.");
});

for (const viewport of [
  { width: 1440, height: 900 },
  { width: 390, height: 844 },
]) {
  test(`program skills switch and effect policy at ${viewport.width}px`, async ({ page }) => {
    await openNewPlaneEditor(page, viewport);
    await openEditorStep(page, "Features");
    const programs = page.getByRole("switch", { name: "Program skills", exact: true });
    await expect(programs).toHaveCount(0);
    await page.getByRole("switch", { name: "Skills", exact: true }).check();
    await expect(programs).not.toBeChecked();
    const authoring = page.getByRole("switch", { name: "Model creates skills", exact: true });
    await expect(authoring).toHaveCount(0);
    await programs.check();
    await expect(authoring).toBeChecked();
    const effects = page.getByRole("group", { name: "Effects of model skills" });
    const effect = (label) => effects.getByRole("checkbox", { name: new RegExp(`^${label}`) });
    await expect(effect("Read")).toBeChecked();
    await expect(effect("Device")).toBeChecked();
    await effect("Write").check();
    await effect("Device").uncheck();
    await expectNoHorizontalOverflow(page);
    await effects.scrollIntoViewIfNeeded();
    await capturePrism(page, "program-skills");
    expect((await generatedPlane(page)).skills).toEqual({
      enabled: true,
      programs: { enabled: true, model_authoring: { allowed_effects: ["read", "write"] } },
    });

    // No selected effect is a value of its own.
    await openEditorStep(page, "Features");
    await effect("Write").uncheck();
    await effect("Read").uncheck();
    expect((await generatedPlane(page)).skills.programs.model_authoring.allowed_effects).toEqual([]);
  });
}

const INKLING_PATH =
  "/mnt/demo-volume/naim/storage/model-directory/OpenUncensored/Inkling-2-Mini-Uncensored";
const inklingLibraryItem = {
  name: "Inkling-2-Mini-Uncensored",
  model_id: "OpenUncensored/Inkling-2-Mini-Uncensored",
  node_name: "buildhost",
  path: INKLING_PATH,
  paths: [INKLING_PATH],
  format: "model-directory",
  kind: "directory",
  quantization: "base",
  size_bytes: 20_200_000_000,
  status: "completed",
};
const inklingModel = (served) => ({
  source: { type: "library", ref: "OpenUncensored/Inkling-2-Mini-Uncensored", path: INKLING_PATH },
  materialization: { mode: "reference", local_path: INKLING_PATH },
  served_model_name: served,
});
const profile = (model) => ({
  ...(model ? { model } : {}),
  max_prompt_tokens: 24576,
  completion_policy: { max_tokens: 4096, max_total_completion_tokens: 4096, max_continuations: 0, max_elapsed_time_ms: 150000, response_mode: "normal" },
});
const multiModelPlane = { name: "sampleapp-demo-shared", state: "running", plane_mode: "llm", generation: 24, applied_generation: 24 };
const multiModelDetail = {
  name: "sampleapp-demo-shared",
  plane_name: "sampleapp-demo-shared",
  state: "running",
  desired_state_v2: {
    version: 2,
    plane_name: "sampleapp-demo-shared",
    plane_mode: "llm",
    protected: true,
    model: inklingModel("sampleapp-classifier"),
    runtime: { engine: "vllm", distributed_backend: "mp", workers: 1, max_num_seqs: 1, gpu_memory_utilization: 0.42 },
    placement: { execution_node: "buildhost" },
    worker: { gpu_device: "0" },
    resources: { worker: { share_mode: "shared", gpu_fraction: 0.45, memory_cap_mb: 44000 } },
    models: [
      {
        name: "planner",
        model: inklingModel("sampleapp-planner"),
        runtime: { gpu_memory_utilization: 0.42 },
        worker: { gpu_device: "0" },
        resources: { worker: { share_mode: "shared", gpu_fraction: 0.45, memory_cap_mb: 44000 } },
      },
    ],
    interaction: { profiles: { action: profile("planner"), analysis: profile("") } },
  },
};

for (const viewport of [{ width: 1440, height: 900 }, { width: 390, height: 844 }]) {
  test(`agent office roles get a priority at ${viewport.width}px`, async ({ page }) => {
    await openNewPlaneEditor(page, viewport);
    await openEditorStep(page, "Features");
    const office = page.getByRole("switch", { name: "Agent office", exact: true });
    await expect(office).not.toBeChecked();
    const addRole = page.getByRole("button", { name: "Add to Roles", exact: true });
    await expect(addRole).toHaveCount(0);
    await office.check();
    await expect(planeField(page, "office.limits.max_agents")).toHaveAttribute("placeholder", "Default: 8");

    for (const [index, name, priority, agents, prompt] of [
      [0, "classifier", "0", "2", "You classify the request."],
      [1, "planner", "5", "", "You plan the work."],
    ]) {
      await addRole.click();
      await planeField(page, `office.roles.${index}.name`).fill(name);
      await planeField(page, `office.roles.${index}.priority`).fill(priority);
      await planeField(page, `office.roles.${index}.agents`).fill(agents);
      await planeField(page, `office.roles.${index}.prompt`).fill(prompt);
    }
    await expectNoHorizontalOverflow(page);

    // The editor shows the errors after a save attempt.
    const priority = planeField(page, "office.roles.1.priority");
    await priority.fill("101");
    await page.route("**/api/v1/plane-editor/validation", (route) => route.fulfill({
      contentType: "application/json",
      body: JSON.stringify({ status: "ok", valid: false, errors: ["desired-state v2 office.roles[1].priority must be from 0 to 100"], warnings: [] }),
    }));
    await page.getByRole("button", { name: "Create plane" }).click();
    await page.getByRole("button", { name: "Agent office / Roles / 2 / Priority", exact: true }).first().click();
    await expect(priority).toBeFocused();
    await expect(priority).toHaveAttribute("aria-invalid", "true");
    await capturePrism(page, "office-roles-error");
    await priority.fill("5");
    await expect(priority).not.toHaveAttribute("aria-invalid");

    // Agents in free text: a universal agent and the agent of a role with
    // a fixed number of agents.
    for (const [index, role, text] of [
      [0, "", "Mia: cheerful, short sentences, likes cats; red hair, green coat."],
      [1, "classifier", "Strict classifier: lists, looks for errors."],
    ]) {
      await page.getByRole("button", { name: "Add to Agents", exact: true }).click();
      const select = planeField(page, `office.agents.${index}.role`);
      await expect(select.locator("option")).toHaveText(["Universal", "classifier"]);
      if (role) await select.selectOption({ label: role });
      await planeField(page, `office.agents.${index}.text`).fill(text);
    }
    await expectNoHorizontalOverflow(page);
    await capturePrism(page, "office-agents");

    expect((await generatedPlane(page)).office).toEqual({
      enabled: true,
      roles: [
        { name: "classifier", prompt: "You classify the request.", priority: 0, agents: 2 },
        { name: "planner", prompt: "You plan the work.", priority: 5 },
      ],
      agents: [
        { text: "Mia: cheerful, short sentences, likes cats; red hair, green coat." },
        { role: "classifier", text: "Strict classifier: lists, looks for errors." },
      ],
    });
  });
}

function multiModelRoutes(route, path, json) {
  if (path === "/api/v1/planes/sampleapp-demo-shared") return json(multiModelDetail);
  return undefined;
}

for (const viewport of viewports) {
  test(`plane models section at ${viewport.width}x${viewport.height}`, async ({ page }) => {
    await page.setViewportSize(viewport);
    await mockApi(page, {
      planes: [multiModelPlane],
      handle: multiModelRoutes,
      modelLibrary: { items: [inklingLibraryItem], roots: [], nodes: ["buildhost"], jobs: [] },
    });
    await page.goto("/planes/sampleapp-demo-shared/edit?step=model");
    await expect(page.locator(".plane-model-entry")).toHaveCount(1);
    const entry = page.locator(".plane-model-entry").first();
    await expect(entry.getByLabel("Model name", { exact: true })).toHaveValue("planner");
    await expect(entry.getByLabel("Served model name", { exact: true })).toHaveValue("sampleapp-planner");
    await expect(entry.getByLabel("GPU device")).toHaveValue("0");
    await expect(page.getByLabel("Profile action")).toHaveValue("planner");
    await expect(page.getByLabel("Profile analysis")).toHaveValue("primary");
    await expectNoHorizontalOverflow(page);
    await entry.scrollIntoViewIfNeeded();
    await capturePrism(page, "plane-models");

    await page.getByRole("button", { name: "Add model", exact: true }).click();
    const added = page.locator(".plane-model-entry").nth(1);
    await expect(added.getByLabel("Model name", { exact: true })).toHaveValue("model-1");
    await added.locator(".model-library-picker-row").first().click();
    await expect(added.getByLabel("Served model name", { exact: true })).toHaveValue("fixture-model");
    await added.getByLabel("Served model name", { exact: true }).fill("sampleapp-reviewer");
    await page.getByLabel("Profile analysis").selectOption("model-1");
    await expectNoHorizontalOverflow(page);
    await added.scrollIntoViewIfNeeded();
    await capturePrism(page, "plane-models-added");

    await openEditorStep(page, "Advanced");
    await page.getByText("Generated JSON", { exact: true }).click();
    const generated = page.locator("#plane-editor-json");
    await expect(generated).toContainText('"name": "model-1"');
    await expect(generated).toContainText('"served_model_name": "sampleapp-reviewer"');
    await expect(generated).toContainText('"model": "model-1"');
  });
}

for (const viewport of [{ width: 1440, height: 900 }, { width: 768, height: 1024 }, { width: 390, height: 844 }]) {
  test(`placement puts workers on worker nodes at ${viewport.width}px`, async ({ page }) => {
    await openNewPlaneEditor(page, viewport);
    await expect(page.getByText(/^All services and workers on buildhost/)).toBeVisible();
    await openMoreSettings(page, "Placement");
    await page.getByRole("button", { name: "Add to Worker nodes", exact: true }).click();
    await planeField(page, "placement.worker_nodes.0").fill("gpu-a");
    await expect(page.getByText(/workers on gpu-a\.$/)).toBeVisible();
    await planeField(page, "placement.services.app").fill("store01");
    await expect(page.getByText(/app on store01; workers on gpu-a\.$/)).toBeVisible();
    await expectNoHorizontalOverflow(page);
    await capturePrism(page, "placement-worker-nodes");

    await openEditorStep(page, "Advanced");
    await page.getByRole("switch", { name: "Application", exact: true }).check();
    await planeField(page, "app.image").fill("registry.example/web:1");
    await planeField(page, "app.env").fill("MODE=demo\nURL=http://a/?x=1");
    await planeField(page, "app.storage.size_gb").fill("8");
    await expectNoHorizontalOverflow(page);
    await capturePrism(page, "application");

    const generated = await generatedPlane(page);
    expect(generated.placement).toEqual({ execution_node: "buildhost", worker_nodes: ["gpu-a"], services: { app: "store01" } });
    expect(generated.app).toEqual({
      enabled: true, image: "registry.example/web:1", env: { MODE: "demo", URL: "http://a/?x=1" }, storage: { size_gb: 8 },
    });
    expect(generated.topology).toBeUndefined();
  });
}

for (const viewport of [{ width: 1440, height: 900 }, { width: 768, height: 1024 }, { width: 390, height: 844 }]) {
  test(`llama.cpp has no backend select and offers MTP at ${viewport.width}px`, async ({ page }) => {
    await openNewPlaneEditor(page, viewport);
    await openEditorStep(page, "Model and engine");
    const engine = planeField(page, "runtime.engine");
    await expect(engine.locator("option:checked")).toHaveText("llama.cpp");
    const backend = planeField(page, "runtime.distributed_backend");
    await expect(backend).toHaveCount(0);
    await openMoreSettings(page, "Runtime");
    await planeField(page, "runtime.speculative_config.method").selectOption({ label: "mtp" });
    await planeField(page, "runtime.speculative_config.num_speculative_tokens").fill("2");
    await expectNoHorizontalOverflow(page);
    await capturePrism(page, "llama-mtp");
    expect((await generatedPlane(page)).runtime).toMatchObject({
      engine: "llama.cpp", speculative_config: { method: "mtp", num_speculative_tokens: 2 },
    });

    await openEditorStep(page, "Model and engine");
    await engine.selectOption({ label: "vllm" });
    await expect(backend).toBeVisible();
    await expectNoHorizontalOverflow(page);
  });
}

test("a compute plane shows only its own sections", async ({ page }) => {
  await openNewPlaneEditor(page, { width: 1440, height: 900 });
  await planeField(page, "plane_name").fill("job");
  await planeField(page, "plane_mode").selectOption({ label: "compute" });
  await openEditorStep(page, "Model and engine");
  await expect(page.getByRole("heading", { name: "Worker", exact: true }).first()).toBeVisible();
  await expect(page.getByRole("heading", { name: "Model", exact: true })).toHaveCount(0);
  const generated = await generatedPlane(page);
  expect(generated).toMatchObject({ plane_name: "job", plane_mode: "compute", runtime: { engine: "custom" } });
  expect(generated.model).toBeUndefined();
});

test("an error opens a closed field of another step", async ({ page }) => {
  await openNewPlaneEditor(page, { width: 1440, height: 900 });
  await page.route("**/api/v1/plane-editor/validation", (route) => route.fulfill({
    contentType: "application/json",
    body: JSON.stringify({ status: "ok", valid: false, errors: ["desired-state v2 runtime.llama_ctx_size is too large"], warnings: [] }),
  }));
  await planeField(page, "plane_name").fill("demo");
  await page.getByRole("button", { name: "Create plane" }).click();
  await page.getByRole("button", { name: /Llama\.cpp ctx size$/ }).click();
  await expect(planeField(page, "runtime.llama_ctx_size")).toBeFocused();
  await expect(planeField(page, "runtime.llama_ctx_size")).toHaveAttribute("aria-invalid", "true");

  // A new plane does not replace a plane with the same name.
  await page.route("**/api/v1/plane-editor/validation", (route) => route.fulfill({
    contentType: "application/json",
    body: JSON.stringify({ status: "ok", valid: true, errors: [], warnings: [] }),
  }));
  let created = null;
  await page.route("**/api/v1/planes", (route) => {
    if (route.request().method() !== "POST") return route.fallback();
    created = route.request().postDataJSON();
    return route.fulfill({
      status: 409, contentType: "application/json",
      body: JSON.stringify({ status: "error", error: { code: "generation_conflict", message: "generation 2" } }),
    });
  });
  await page.getByRole("button", { name: "Create plane" }).click();
  await expect(page.locator(".error-banner")).toContainText("A plane with this name already exists.");
  expect(created.expected_generation).toBe(0);
});

test("a new office tool keeps its JSON parameters", async ({ page }) => {
  await openNewPlaneEditor(page, { width: 1440, height: 900 });
  await openEditorStep(page, "Features");
  await page.getByRole("switch", { name: "Agent office", exact: true }).check();
  await openMoreSettings(page, "Agent office");
  await page.getByRole("button", { name: /^Add entry to .*tools$/i }).click();
  await page.locator('[id^="plane_office_tools_"][id$="_parameters"]').fill('{"type": "object"}');
  const tools = (await generatedPlane(page)).office.tools;
  expect(Object.values(tools)).toEqual([{ parameters: { type: "object" } }]);
});

test("a controller without the plane schema gives one message and no form", async ({ page }) => {
  await mockApi(page, {
    handle: (route, path) => (path.startsWith("/api/v1/plane-editor/")
      ? route.fulfill({ status: 404, contentType: "application/json", body: JSON.stringify({ status: "not_found", message: "not found" }) })
      : undefined),
  });
  await page.goto("/planes/new");
  await expect(page.getByText(/This controller does not give the schema of a plane/)).toBeVisible();
  await expect(page.getByRole("button", { name: "Create plane" })).toHaveCount(0);
  await expectNoHorizontalOverflow(page);
  await capturePrism(page, "plane-editor-no-schema");
  await page.getByRole("button", { name: "Back", exact: true }).click();
  await expect(page).toHaveURL(/\/planes$/);
});

test("each kind of plane opens and a save sends only the changed field", async ({ page }, testInfo) => {
  test.skip(testInfo.project.name !== "desktop-chromium", "The state does not depend on the browser.");
  test.slow();
  let plane;
  const writes = [];
  await mockApi(page, {
    handle: (route, path, json) => {
      if (path !== `/api/v1/planes/${plane?.plane_name}`) return undefined;
      const method = route.request().method();
      if (method !== "GET") writes.push({ method, body: route.request().postDataJSON() });
      return json({ plane_name: plane.plane_name, state: "stopped", desired_state_v2: plane });
    },
  });
  for (plane of planes) {
    writes.length = 0;
    await page.goto(`/planes/${plane.plane_name}/edit`);
    for (const step of ["Model and engine", "Features", "Advanced"]) await openEditorStep(page, step);
    await page.getByRole("button", { name: "Save staged changes" }).click();
    await expect(page.locator(".error-banner")).toHaveText("No changes to save.");
    await openEditorStep(page, "Basics");
    await planeField(page, "district").fill("edited");
    await page.getByRole("button", { name: "Save staged changes" }).click();
    await expect.poll(() => writes).toEqual([{ method: "PATCH", body: { patch: { district: "edited" } } }]);
  }
});

test("a change that makes other values invalid can be taken back", async ({ page }) => {
  let plane;
  const writes = [];
  await mockApi(page, {
    handle: (route, path, json) => {
      if (path !== `/api/v1/planes/${plane?.plane_name}`) return undefined;
      if (route.request().method() !== "GET") writes.push(route.request().postDataJSON());
      return json({ plane_name: plane.plane_name, state: "stopped", desired_state_v2: plane });
    },
  });
  const open = async (stored, step) => {
    plane = stored;
    await page.goto(`/planes/${plane.plane_name}/edit`);
    await openEditorStep(page, step);
  };
  const expectNoChange = async () => {
    await page.getByRole("button", { name: "Save staged changes" }).click();
    await expect(page.locator(".error-banner")).toHaveText("No changes to save.");
    expect(writes).toEqual([]);
  };

  await open(planes.find(({ runtime }) => runtime.engine === "vllm" && runtime.distributed_backend), "Model and engine");
  const engine = planeField(page, "runtime.engine");
  await engine.selectOption({ label: "llama.cpp" });
  await expect(planeField(page, "runtime.distributed_backend")).toHaveCount(0);
  await engine.selectOption({ label: "vllm" });
  await expect(planeField(page, "runtime.distributed_backend")).toBeVisible();
  await expectNoChange();

  await open(planes.find(({ models, interaction }) => models && !interaction?.response_protocol), "Features");
  const protocol = planeField(page, "interaction.response_protocol");
  const before = await protocol.inputValue();
  await protocol.selectOption({ label: "public-v1" });
  await protocol.selectOption(before);
  await expectNoChange();
});

test("a field of Isolated Browsing keeps the focus while the operator types", async ({ page }) => {
  await openNewPlaneEditor(page, { width: 1440, height: 900 });
  await openEditorStep(page, "Features");
  await page.getByRole("switch", { name: "Isolated Browsing", exact: true }).check();
  await openMoreSettings(page, "Isolated Browsing");
  const image = planeField(page, "webgateway.image");
  await image.click();
  await page.keyboard.type("example/image:dev");
  await expect(image).toBeFocused();
  await expect(image).toHaveValue("example/image:dev");
});

// A stored plane with fields that the form does not show or that it puts
// defaults in place of. A local fixture, not a production plane.
const keepFieldsState = {
  version: 2,
  plane_name: "keep-fields-demo",
  plane_mode: "llm",
  protected: false,
  runtime: { engine: "llama.cpp", gpu_backend: "cuda", workers: 1, max_model_len: 32768, max_num_seqs: 4, gpu_memory_utilization: 0.9, enable_prefix_caching: false },
  network: { gateway_port: 18084, inference_port: 18094, server_name: "keep-fields-demo.local", rendezvous_port: 29500 },
  placement: { execution_node: "buildhost" },
  resources: { worker: { placement_mode: "auto", share_mode: "exclusive", gpu_fraction: 1, memory_cap_mb: 24576 }, shared_disk_gb: 40 },
  model: {
    source: { type: "library", ref: "Qwen/Qwen3.6-35B-A3B", path: LONG_SOURCE_PATH },
    materialization: { mode: "reference", local_path: LONG_SOURCE_PATH, source_node_name: "store01", keep_source: true },
    served_model_name: "keep-fields-demo",
  },
  interaction: {
    system_prompt: "You answer about the demo.",
    response_streaming_enabled: true,
    default_response_language: "en",
    supported_response_languages: ["en", "de"],
    follow_user_language: false,
  },
  infer: { replicas: 1 },
  skills: {
    enabled: true,
    image: "registry.example/naim/skills:demo",
    publish: [{ host_port: 18200, container_port: 18200 }],
    programs: { enabled: true, services: [{ name: "cluster", url: "http://cluster.example:18300" }] },
  },
  later_section: { value: "a field that the schema does not have" },
  knowledge: {
    enabled: true,
    service_id: "kv_demo",
    selection_mode: "latest",
    selected_knowledge_ids: ["knowledge-1"],
    context_policy: { include_graph: false, max_graph_depth: 1, token_budget: 512 },
  },
  app: { enabled: false },
};

for (const viewport of [{ width: 1440, height: 900 }, { width: 768, height: 1024 }, { width: 390, height: 844 }]) {
  test(`a plane edit saves only the changed fields at ${viewport.width}px`, async ({ page }) => {
    await page.setViewportSize(viewport);
    const writes = [];
    await mockApi(page, {
      planes: [{ name: "keep-fields-demo", state: "stopped", plane_mode: "llm", generation: 3, applied_generation: 3 }],
      handle: (route, path, json) => {
        if (path !== "/api/v1/planes/keep-fields-demo") return undefined;
        const method = route.request().method();
        if (method !== "GET") writes.push({ method, body: route.request().postDataJSON() });
        return json({ name: "keep-fields-demo", plane_name: "keep-fields-demo", state: "stopped", desired_generation: 3, desired_state_v2: keepFieldsState });
      },
    });
    await page.goto("/planes/keep-fields-demo/edit?step=advanced");
    await expect(page.getByRole("heading", { name: "Edit plane keep-fields-demo", exact: true })).toBeVisible();
    await expect(page.locator(".editor-copy")).toHaveText(
      "Saving stages only the fields that you change. Other stored fields stay as they are. The Advanced step shows the desired state after save.",
    );

    // A save without changes sends nothing.
    await page.getByRole("button", { name: "Save staged changes" }).click();
    await expect(page.locator(".error-banner")).toHaveText("No changes to save.");
    expect(writes).toEqual([]);
    await expectNoHorizontalOverflow(page);
    await capturePrism(page, "plane-edit-no-changes");

    await openEditorStep(page, "Model and engine");
    await planeField(page, "runtime.max_num_seqs").fill("8");
    const preview = await generatedPlane(page);
    await expect(page.getByText("Desired state v2 JSON after save", { exact: true })).toBeVisible();
    expect(preview).toEqual({ ...keepFieldsState, runtime: { ...keepFieldsState.runtime, max_num_seqs: 8 } });
    await expectNoHorizontalOverflow(page);
    await page.locator("#plane-editor-json").scrollIntoViewIfNeeded();
    await capturePrism(page, "plane-edit-json-after-save");

    await page.getByRole("button", { name: "Save staged changes" }).click();
    await expect.poll(() => writes.length).toBe(1);
    expect(writes[0]).toEqual({
      method: "PATCH", body: { patch: { runtime: { max_num_seqs: 8 } }, expected_generation: 3 },
    });
  });
}

for (const viewport of [{ width: 1440, height: 900 }, { width: 768, height: 1024 }, { width: 390, height: 844 }]) {
  test(`a plane save shows the check and the restart of the server at ${viewport.width}px`, async ({ page }) => {
    await page.setViewportSize(viewport);
    const name = "keep-fields-demo";
    const plane = { name, state: "running", plane_mode: "llm", generation: 3, applied_generation: 3, staged_update: false };
    const requests = [];
    let reason = "desired-state v2 runtime.max_num_seqs is too high for the free GPU memory of buildhost";
    let dashboards = 0;
    await mockApi(page, {
      planes: [plane],
      handle: (route, path, json) => {
        const method = route.request().method();
        if (path === `/api/v1/planes/${name}/dashboard`) dashboards += 1;
        if (method !== "GET" && path.includes("/plane")) requests.push(`${method} ${path}`);
        if (path === "/api/v1/plane-editor/validation") {
          expect(route.request().postDataJSON()).toEqual({ plane_name: name, patch: { runtime: { max_num_seqs: 8 } } });
          return json({ status: "ok", valid: !reason, errors: reason ? [reason] : [], warnings: [] });
        }
        if (path === `/api/v1/planes/${name}/restart`) {
          Object.assign(plane, { state: "stopped", staged_update: true });
          return route.fulfill({
            status: 409,
            contentType: "application/json",
            body: JSON.stringify({
              status: "error", plane_state: "stopped",
              error: { code: "start_refused", message: "The plane is stopped. It cannot start: node buildhost is not connected" },
            }),
          });
        }
        if (path !== `/api/v1/planes/${name}`) return undefined;
        if (method === "PATCH") {
          Object.assign(plane, { generation: 4, staged_update: true });
          return json({ status: "ok", action: "upsert-plane-state", exit_code: 0, output: "", restart_required: true });
        }
        return json({ plane_name: name, desired_state_v2: keepFieldsState, planes: [plane] });
      },
    });
    // Each connection gives one event, which makes the page read the state again.
    await page.route("**/api/v1/live/stream*", (route) => route.fulfill({
      contentType: "text/event-stream",
      body: "retry: 1000\nevent: events.host-observation.reported\ndata: {}\n\n",
    }));
    await page.goto(`/planes/${name}/edit?step=model`);
    await planeField(page, "runtime.max_num_seqs").fill("8");

    // The server refuses the change: nothing is saved.
    await page.getByRole("button", { name: "Save changes" }).click();
    await expect(page.locator(".error-banner")).toContainText(reason);
    await expect(page.locator(".plane-field.has-error")).toContainText(reason);
    expect(requests).toEqual(["POST /api/v1/plane-editor/validation"]);
    await expectNoHorizontalOverflow(page);
    await capturePrism(page, "plane-edit-server-check");

    reason = "";
    await page.getByRole("button", { name: "Save changes" }).click();
    const dialog = page.getByRole("dialog");
    await expect(dialog).toContainText("requires a restart to take effect");
    await capturePrism(page, "plane-edit-restart-question");
    await dialog.getByRole("button", { name: "Restart now" }).click();

    // The restart is one request. The plane stopped, and it cannot start.
    await expect(page.locator(".error-banner").first()).toContainText("The plane is stopped. It cannot start");
    const before = dashboards;
    await expect.poll(() => dashboards).toBeGreaterThan(before + 1);
    await expect(page.locator(".hero-status-card .status-chip").first()).toHaveAttribute("title", "Controller API status");
    await expect(page.locator(".error-banner").first()).toContainText("The plane is stopped. It cannot start");
    expect(requests.slice(1)).toEqual([
      "POST /api/v1/plane-editor/validation",
      `PATCH /api/v1/planes/${name}`,
      `POST /api/v1/planes/${name}/restart`,
    ]);
    await expect(page.getByRole("button", { name: "Start plane" })).toBeEnabled();
    await expectNoHorizontalOverflow(page);
    await capturePrism(page, "plane-restart-refused");
  });
}

for (const viewport of [{ width: 1440, height: 900 }, { width: 390, height: 844 }]) {
  test(`a plane save asks before a service loses its data and shows a conflict at ${viewport.width}px`, async ({ page }) => {
    await page.setViewportSize(viewport);
    const name = "keep-fields-demo";
    const writes = [];
    const loss = "The Skills service will not run. The plane does not use its stored data after the next start. The disk stays on the node buildhost.";
    const advice = "Knowledge is on, but no record is selected.";
    let conflict = true;
    await mockApi(page, {
      planes: [{ name, state: "running", plane_mode: "llm", generation: 3, applied_generation: 3 }],
      handle: (route, path, json) => {
        if (path === "/api/v1/plane-editor/validation") {
          return json({
            status: "ok", valid: true, errors: [],
            warnings: [
              { code: "data_not_used", message: loss, detaches_data: true },
              { code: "no_knowledge_selected", message: advice, detaches_data: false },
            ],
          });
        }
        if (path !== `/api/v1/planes/${name}`) return undefined;
        if (route.request().method() === "PATCH") {
          writes.push(route.request().postDataJSON());
          return conflict
            ? route.fulfill({
                status: 409, contentType: "application/json",
                body: JSON.stringify({ status: "error", error: { code: "generation_conflict", message: "generation 4" } }),
              })
            : json({ status: "ok", restart_required: true });
        }
        return json({ plane_name: name, desired_generation: 3, desired_state_v2: keepFieldsState, planes: [{ name, state: "running" }] });
      },
    });
    await page.goto(`/planes/${name}/edit?step=features`);
    await page.getByRole("switch", { name: "Skills", exact: true }).uncheck();
    const save = page.getByRole("button", { name: "Save changes" });
    await save.click();
    const dialog = page.getByRole("dialog");
    await expect(dialog).toContainText(loss);
    await capturePrism(page, "plane-edit-detach-data");
    await dialog.getByRole("button", { name: "Cancel" }).click();
    expect(writes).toEqual([]);
    await expect(page.getByText(advice)).toBeVisible();
    await capturePrism(page, "plane-edit-warnings");

    await save.click();
    await dialog.getByRole("button", { name: "Save the change" }).click();
    await expect(page.locator(".error-banner")).toContainText("Nothing of your change is saved");
    expect(writes.at(-1).expected_generation).toBe(3);
    await expectNoHorizontalOverflow(page);
    await capturePrism(page, "plane-edit-conflict");

    conflict = false;
    await save.click();
    await dialog.getByRole("button", { name: "Save the change" }).click();
    await expect(dialog).toContainText("requires a restart to take effect");
    await dialog.getByRole("button", { name: "Restart later" }).click();
    await expect(page).toHaveURL(new RegExp(`/planes/${name}$`));
    await expect(page.getByText(`The plane is saved. ${advice}`)).toBeVisible();
    await capturePrism(page, "plane-edit-saved-advice");
  });
}

for (const viewport of [{ width: 1440, height: 900 }, { width: 768, height: 1024 }, { width: 390, height: 844 }]) {
  test(`the plane list shows why a plane did not restart at ${viewport.width}px`, async ({ page }) => {
    await page.setViewportSize(viewport);
    const planes = ["alpha", "beta"].map((name) => (
      { name, state: "running", plane_mode: "llm", generation: 4, applied_generation: 3, staged_update: true }));
    await mockApi(page, {
      planes,
      handle: (route, path, json) => {
        if (/^\/api\/v1\/planes\/alpha\/(re)?start$/.test(path)) {
          planes[0].state = "stopped";
          return route.fulfill({
            status: 409,
            contentType: "application/json",
            body: JSON.stringify({
              status: "error", plane_state: "stopped",
              error: { code: "start_refused", message: "The plane is stopped. It cannot start: node buildhost is not connected" },
            }),
          });
        }
        const name = /^\/api\/v1\/planes\/(alpha|beta)$/.exec(path)?.[1];
        return name ? json({ plane_name: name, desired_state_v2: keepFieldsState, planes }) : undefined;
      },
    });
    await page.goto("/planes");
    await page.getByRole("button", { name: "Restart", exact: true }).first().click();
    await expect(page.locator(".error-banner")).toHaveText(
      "alpha: The plane is stopped. It cannot start: node buildhost is not connected",
    );
    await expectNoHorizontalOverflow(page);
    await capturePrism(page, "plane-list-restart-refused");
    const pages = page.getByRole("navigation", { name: "Operator sections" });
    await pages.getByRole("link", { name: "Models" }).click();
    await expect(page).toHaveURL(/\/models$/);
    await pages.getByRole("link", { name: "Planes" }).click();
    await expect(page.getByRole("button", { name: /^plane alpha / })).toBeVisible();
    await expect(page.locator(".error-banner")).toHaveCount(0);
    await page.getByRole("button", { name: "Start", exact: true }).click();
    await expect(page.locator(".error-banner")).toBeVisible();

    // The error goes to the page of its plane and ends when the user leaves that page.
    await page.getByRole("button", { name: /^plane alpha / }).click();
    await expect(page.locator(".error-banner").first()).toHaveText(
      "The plane is stopped. It cannot start: node buildhost is not connected",
    );
    await page.getByRole("link", { name: "All planes" }).click();
    await page.getByRole("button", { name: /^plane beta / }).click();
    await expect(page.getByRole("button", { name: "Restart plane" })).toBeVisible();
    await expect(page.locator(".error-banner")).toHaveCount(0);
  });
}
