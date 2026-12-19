import axe from "axe-core";
import { expect, test } from "@playwright/test";
import { installApiFixtures } from "./apiFixtures.js";
import { stopMotion } from "./stopMotion.js";

// [URL path, screenshot name, page heading]
const views = [
  ["/", "overview", "Fleet overview"],
  ["/campus", "campus", "Avenues"],
  ["/campus?view=plain", "campus-plain", "Plain view"],
  ["/planes", "planes", "Plane registry"],
  ["/planes/new", "plane-editor", "New plane"],
  ["/models", "models", "Model Library"],
  ["/models/add", "add-model", "Add model"],
  ["/training", "training", "Training"],
  ["/nodes", "nodes", "Naim nodes"],
  ["/nodes/diagnostics", "node-diagnostics", "Node diagnostics"],
  ["/knowledge", "knowledge", "Canonical Knowledge Vault"],
  ["/skills", "skills", "Global skill catalog"],
  ["/skills?view=plane", "plane-skills", "Plane skills"],
  ["/access", "access", "User profile"],
  ["/settings", "settings", "Hugging Face"],
  ["/settings/training", "training-settings", "Executors and access"],
];

test("Completed model deletions are folded and do not push the catalog down", async ({ page }) => {
  await installApiFixtures(page);
  const deletion = (id, status, fields = {}) => ({
    id, status, job_kind: "deletion", model_id: `model-${id}`, path: `/models/${id}`,
    node_name: "", can_hide: true, can_delete: true, ...fields,
  });
  const completed = Array.from({ length: 12 }, (_, index) => deletion(`done-${index}`, "completed"));
  let jobs = [
    ...completed,
    deletion("active", "running", { can_hide: false, can_delete: false }),
    deletion("broken", "failed", { error_message: "The disk is read-only.", remaining_paths: ["/models/broken/a"] }),
  ];
  // The page polls the jobs while a deletion is active.
  await page.route(/\/api\/v1\/model-library(\/jobs)?$/, (route) => route.fulfill({
    contentType: "application/json",
    body: JSON.stringify({ items: [], roots: ["/models"], jobs, nodes: [] }),
  }));
  await page.goto("/models");
  const panel = page.locator(".model-deletions-panel");
  await expect(panel.locator("article:visible")).toHaveCount(2);
  await expect(panel.getByText("The disk is read-only.")).toBeVisible();
  await expect(panel.getByText("model-active")).toBeVisible();
  const summary = panel.getByText("Completed deletions (12)");
  await summary.click();
  await page.waitForResponse("**/api/v1/model-library/jobs");
  await expect(panel.locator("article:visible")).toHaveCount(14);
  await expect(panel.getByText("model-done-11")).toBeVisible();
  expect(await page.evaluate(() => document.documentElement.scrollWidth <= window.innerWidth)).toBe(true);

  jobs = completed;
  await page.reload();
  await expect(summary).toBeVisible();
  await expect(panel.locator("article:visible")).toHaveCount(0);
});

test("Hugging Face login uses settings and clears the token field", async ({ page }) => {
  await installApiFixtures(page);
  let submittedToken = "";
  await page.route("**/api/v1/model-library/huggingface-auth", async (route) => {
    if (route.request().method() === "POST") {
      submittedToken = route.request().postDataJSON().token;
      return route.fulfill({
        status: 200,
        contentType: "application/json",
        body: JSON.stringify({ connected: true, username: "hf-user" }),
      });
    }
    return route.fulfill({
      status: 200,
      contentType: "application/json",
      body: JSON.stringify({ connected: false, username: "" }),
    });
  });
  await page.goto("/settings");
  const tokenField = page.getByLabel("Hugging Face read token");
  await tokenField.fill("hf_test_read_token_1234567890");
  await page.getByRole("button", { name: "Connect account" }).click();
  await expect(page.locator(".subpanel [role='status']")).toContainText("Connected as hf-user");
  await expect(tokenField).toHaveValue("");
  expect(submittedToken).toBe("hf_test_read_token_1234567890");
});

test("A rejected Hugging Face token keeps the NAIM session", async ({ page }) => {
  await installApiFixtures(page);
  await page.route("**/api/v1/model-library/huggingface-auth", async (route) => {
    if (route.request().method() === "POST") {
      return route.fulfill({
        status: 401,
        contentType: "application/json",
        body: JSON.stringify({
          status: "authentication_failed",
          message: "Hugging Face rejected the token or is unavailable",
        }),
      });
    }
    return route.fulfill({
      status: 200,
      contentType: "application/json",
      body: JSON.stringify({ connected: false, username: "" }),
    });
  });
  await page.goto("/settings");
  const tokenField = page.getByLabel("Hugging Face read token");
  await tokenField.fill("hf_invalid_read_token_1234567890");
  await page.getByRole("button", { name: "Connect account" }).click();
  await expect(page.getByRole("alert")).toContainText("Hugging Face rejected the token");
  await expect(tokenField).toHaveValue("");
  await expect(page.getByRole("heading", { name: "Hugging Face" })).toBeVisible();
});

function collectRuntimeErrors(page) {
  const errors = [];
  page.on("pageerror", (error) => errors.push(`pageerror: ${error.message}`));
  page.on("console", (message) => {
    if (message.type() === "error") errors.push(`console: ${message.text()}`);
  });
  return errors;
}

function visibleControlAudit() {
  const visible = (element) => {
    const style = getComputedStyle(element);
    const rect = element.getBoundingClientRect();
    return (
      !element.closest('[aria-hidden="true"], [inert]') &&
      style.display !== "none" &&
      style.visibility !== "hidden" &&
      rect.width > 0 &&
      rect.height > 0
    );
  };
  return Array.from(document.querySelectorAll("main button, aside button, main a[href]"))
    .filter(visible)
    .flatMap((element) => {
      const label =
        element.getAttribute("aria-label") ||
        element.textContent?.trim() ||
        element.getAttribute("title") ||
        "<unnamed>";
      const issues = [];
      const rect = element.getBoundingClientRect();
      if (label === "<unnamed>") issues.push("has no accessible name");
      if (!element.closest(".tabs, .table-wrap") && (rect.left < -1 || rect.right > innerWidth + 1)) {
        issues.push(`is outside viewport (${rect.left}:${rect.right})`);
      }
      if (element instanceof HTMLButtonElement && !element.disabled) {
        const propsKey = Object.keys(element).find((key) => key.startsWith("__reactProps$"));
        const props = propsKey ? element[propsKey] : undefined;
        let connected = typeof props?.onClick === "function";
        if (!connected && element.type === "submit") {
          const form = element.closest("form");
          const formPropsKey = form
            ? Object.keys(form).find((key) => key.startsWith("__reactProps$"))
            : undefined;
          connected = typeof (formPropsKey ? form[formPropsKey] : undefined)?.onSubmit === "function";
        }
        if (!connected) issues.push("has no click or submit action");
      }
      return issues.length
        ? [`${element.tagName.toLowerCase()} “${label}”: ${issues.join(", ")}`]
        : [];
    });
}

test("all operator views stay within the viewport and expose connected controls", async ({ page }, testInfo) => {
  const runtimeErrors = collectRuntimeErrors(page);
  await installApiFixtures(page);
  for (const [path, view, heading] of views) {
    await test.step(view, async () => {
      await page.goto(path);
      await expect(page.getByRole("heading", { name: heading, exact: true }).first()).toBeVisible();
      // Finish mocked startup requests before the next full document navigation.
      await page.waitForLoadState("networkidle");
      if (view === "knowledge") {
        await expect(
          page.locator(".knowledge-graph-canvas canvas").or(page.getByTestId("knowledge-graph-fallback")),
        ).toBeVisible();
      }
      if (process.env.NAIM_PRISM_GALLERY) {
        const { mkdir } = await import("node:fs/promises");
        await mkdir(process.env.NAIM_PRISM_GALLERY, { recursive: true });
        await page.screenshot({ path: `${process.env.NAIM_PRISM_GALLERY}/${testInfo.project.name}-${view}.png`, fullPage: true });
      }
      const audit = await page.evaluate(visibleControlAudit);
      expect(audit, `${view}: control contract`).toEqual([]);
      const overflow = await page.evaluate(
        () => document.documentElement.scrollWidth - document.documentElement.clientWidth,
      );
      expect(overflow, `${view}: document overflow`).toBeLessThanOrEqual(1);
    });
  }
  expect(runtimeErrors, "browser runtime errors").toEqual([]);
});

test("all operator views have no serious WCAG A/AA violations", async ({ page }) => {
  const runtimeErrors = collectRuntimeErrors(page);
  await installApiFixtures(page);
  await page.addInitScript(axe.source);
  for (const [path, view, heading] of views) {
    await test.step(view, async () => {
      await page.goto(path);
      await expect(page.getByRole("heading", { name: heading, exact: true }).first()).toBeVisible();
      await page.waitForLoadState("networkidle");
      if (view === "knowledge") {
        await expect(
          page.locator(".knowledge-graph-canvas canvas").or(page.getByTestId("knowledge-graph-fallback")),
        ).toBeVisible();
      }
      await stopMotion(page);
      const violations = await page.evaluate(async () => {
        const result = await window.axe.run(document, {
          runOnly: { type: "tag", values: ["wcag2a", "wcag2aa"] },
        });
        return result.violations
          .filter(({ impact }) => impact === "serious" || impact === "critical")
          .map(({ id, impact, nodes }) => ({
            id,
            impact,
            targets: nodes.map(({ target }) => target.join(" ")),
          }));
      });
      expect(violations, `${view}: accessibility`).toEqual([]);
    });
  }
  expect(runtimeErrors, "browser runtime errors").toEqual([]);
});

 test("personal email save enables delivery once and keeps explicit off", async ({ page }) => {
  await installApiFixtures(page);
  let settings = { email: "", configured: false, enabled: false, transport_ready: true, event_types: ["*"], severities: ["error", "critical"], recoveries: true };
  await page.route("**/api/v1/me/notifications/email", async route => {
    // The controller answers 415 to a write that is not declared as JSON.
    if(route.request().method() === "PUT" && !String(route.request().headers()["content-type"] || "").startsWith("application/json")) {
      return route.fulfill({status:415,contentType:"application/json",body:JSON.stringify({status:"json_required"})});
    }
    if(route.request().method() === "PUT") { const input=route.request().postDataJSON(); settings={...settings,...input,enabled:input.enabled ?? !settings.configured,configured:true}; }
    await route.fulfill({contentType:"application/json",body:JSON.stringify(settings)});
  });
  await page.goto("/settings");
  await page.getByRole("textbox",{name:"Recipient email"}).fill("personal@example.com");
  await page.getByRole("button",{name:"Save email settings"}).click();
  const toggle=page.getByRole("checkbox",{name:"Send email notifications"});
  await expect(toggle).toBeChecked();
  await toggle.uncheck(); await page.getByRole("button",{name:"Save email settings"}).click();
  await page.getByRole("checkbox",{name:"Include recovery after a reported problem"}).uncheck();
  await page.getByRole("button",{name:"Save email settings"}).click();
  await expect(toggle).not.toBeChecked();
  expect(settings.enabled).toBe(false);
 });

test("navigation rail preserves sections, keyboard focus and browser preference", async ({ page }, testInfo) => {
  await installApiFixtures(page);
  const errors = [];
  page.on("pageerror", (error) => errors.push(error.message));
  await page.goto("/settings");
  const nav = page.getByRole("navigation", { name: "Operator sections" });
  const toggle = page.getByRole("button", { name: "Collapse navigation", exact: true });
  await expect(toggle).toHaveAttribute("aria-expanded", "true");
  const expectTopAligned = async (button) => {
    const panel = await page.getByRole("complementary", { name: "Navigation panel" }).boundingBox();
    const control = await button.boundingBox();
    expect(control.y - panel.y).toBeGreaterThanOrEqual(0);
    expect(control.y - panel.y).toBeLessThanOrEqual(24);
    const layout = await page.locator(".main-grid").boundingBox();
    expect(Math.abs(panel.y - layout.y)).toBeLessThanOrEqual(1);
  };
  await expectTopAligned(toggle);
  const gallery = process.env.NAIM_NAVIGATION_GALLERY;
  const capture = async (name) => {
    if (!gallery) return;
    const { mkdir } = await import("node:fs/promises");
    await mkdir(gallery, { recursive: true });
    await page.screenshot({ path: `${gallery}/${testInfo.project.name}-${name}.png` });
  };
  await capture("expanded");
  await toggle.focus();
  await page.keyboard.press("Enter");
  const expand = page.getByRole("button", { name: "Expand navigation", exact: true });
  await expect(expand).toBeFocused();
  await expect(expand).toHaveAttribute("aria-expanded", "false");
  await expectTopAligned(expand);
  await expect(nav.getByRole("link")).toHaveCount(10);
  expect((await nav.boundingBox()).width).toBeLessThanOrEqual(56);
  await expect(nav.getByRole("link", { name: "Models", exact: true })).toHaveAttribute("title", /^Models · /);
  await capture("collapsed-keyboard");
  if (testInfo.project.name.startsWith("phone-")) await page.setViewportSize({ width:320, height:780 });
  for (const label of ["Overview", "Campus", "Planes", "Models", "Training", "Nodes", "Knowledge", "Skills", "Access", "Settings"]) {
    await nav.getByRole("link", { name: label, exact: true }).click();
    await expect(nav.getByRole("link", { name: label, exact: true })).toHaveAttribute("aria-current", "page");
    const overflowAudit = await page.evaluate(() => ({
      width: innerWidth,
      scroll: document.documentElement.scrollWidth,
      elements: [...document.querySelectorAll("main *")]
        .filter(el => el.getBoundingClientRect().right > innerWidth + 1)
        .slice(0, 15).map(el => [el.tagName, el.className, el.getBoundingClientRect().right]),
    }));
    expect(overflowAudit.scroll <= overflowAudit.width+1, `${label}: ${JSON.stringify(overflowAudit)}`).toBe(true);
  }
  await page.reload();
  await expect(page.getByRole("button", { name: "Expand navigation", exact: true })).toBeVisible();
  await expect(nav.getByRole("link", { name: "Settings", exact: true })).toHaveAttribute("aria-current", "page");
  await page.getByRole("button", { name: "Expand navigation", exact: true }).click();
  await expect(page.getByRole("button", { name: "Collapse navigation", exact: true })).toBeVisible();
  await expect(nav.locator(".side-menu-title").first()).toBeVisible();
  if (testInfo.project.name.startsWith("phone-")) {
    await page.setViewportSize({ width: 320, height: 780 });
    await page.getByRole("button", { name: "Collapse navigation", exact: true }).click();
    await nav.getByRole("link", { name: "Settings", exact: true }).click();
    const field = page.getByLabel("Recipient email");
    await field.scrollIntoViewIfNeeded();
    const bounds = await field.boundingBox();
    expect(bounds.x).toBeGreaterThan((await nav.boundingBox()).x + (await nav.boundingBox()).width);
    expect(bounds.x + bounds.width).toBeLessThanOrEqual(320);
    await capture("narrow-320");
  }
  expect(errors).toEqual([]);
});

// Reflow and geometry must work independently of the decorative surface.
test("prismatic shell keeps focus and reflows at two hundred percent", async ({ page }) => {
  await installApiFixtures(page);
  await page.setViewportSize({ width: 1440, height: 1000 });
  await page.goto("/settings");
  await page.evaluate(() => { document.documentElement.style.zoom = "2"; });
  const field = page.getByLabel("Recipient email");
  await field.fill("operator@example.com");
  await field.focus();
  await expect(field).toBeFocused();
  expect(await field.evaluate(el => getComputedStyle(el).outlineStyle)).toBe("solid");
  expect(await page.evaluate(() => document.documentElement.scrollWidth <= innerWidth + 1)).toBe(true);
  await page.getByRole("button", { name: "Save email settings" }).scrollIntoViewIfNeeded();
  await expect(page.getByRole("button", { name: "Save email settings" })).toBeVisible();
});

test("access screens use the shared shell and fit a narrow viewport", async ({ page }, testInfo) => {
  for (const setup of [false, true]) {
    await page.route("**/api/v1/auth/state", route => route.fulfill({ contentType:"application/json", body:JSON.stringify({ authenticated:false, setup_required:setup }) }));
    await page.goto("/");
    await expect(page.getByRole("heading", { name:setup ? "Create the first admin" : "Sign in with a passkey" })).toBeVisible();
    const field = page.getByLabel("Username", { exact:true });
    await field.fill("operator");
    expect(await page.evaluate(() => document.documentElement.scrollWidth <= innerWidth + 1)).toBe(true);
    if (process.env.NAIM_PRISM_GALLERY) {
      const { mkdir } = await import("node:fs/promises");
      await mkdir(process.env.NAIM_PRISM_GALLERY, { recursive:true });
      await page.screenshot({ path:`${process.env.NAIM_PRISM_GALLERY}/${testInfo.project.name}-access-${setup ? "setup" : "login"}.png`, fullPage:true });
    }
    await page.unroute("**/api/v1/auth/state");
  }
});


test("model facts stay visible and live event names do not move header status", async ({ page }, testInfo) => {
  await page.addInitScript(() => {
    window.testStreams = [];
    window.EventSource = class extends EventTarget {
      constructor() { super(); window.testStreams.push(this); }
      close() {}
    };
  });
  await installApiFixtures(page);
  await page.route("**/api/v1/model-library", route => route.fulfill({ contentType:"application/json", body:JSON.stringify({
    items: [
      { name:"Orca model", path:"/models/orca.gguf", format:"gguf", quantization:"Q5_K_M", size_bytes:34359738368 },
      { name:"Unknown model", path:"/models/unknown", format:"model-directory", quantization:"base", size_bytes:0 },
      { name:"AWQ model", path:"/models/awq", format:"model-directory", quantization:"AWQ INT4", size_bytes:8589934592 }
    ], roots:["/models"], jobs:[], nodes:[]
  }) }));
  await page.goto("/models");
  await expect(page.getByRole("heading", { name:"Model Library" })).toBeVisible();
  const card = name => page.locator(".models-catalog-panel article").filter({ has:page.getByText(name, { exact:true }) });
  await expect(card("Orca model").locator(".model-library-facts")).toContainText("File size32 GBQuantizationQ5_K_MFormatgguf");
  await expect(card("Unknown model").locator(".model-library-facts")).toContainText("File sizeNot availableQuantizationNot specified");
  await expect(card("AWQ model").locator(".model-library-facts")).toContainText("AWQ INT4");
  const boxes = () => page.locator(".hero-meta, .hero-status-user, .hero-status-card .status-chip, .hero-status-refresh, .hero-status-event").evaluateAll(nodes => nodes.map(node => {
    const { x,y,width,height } = node.getBoundingClientRect(); return { x,y,width,height };
  }));
  const initial = await boxes();
  for (const name of ["model-library.downloaded", "host-registry.storage-role-updated", "host-assignment.failed"]) {
    await page.evaluate(name => window.testStreams.forEach(stream => stream.dispatchEvent(new Event(`events.${name}`))), name);
    await expect(page.locator(".hero-status-event")).toHaveText(`Event ${name}`);
    expect(await boxes()).toEqual(initial);
  }
  expect(await page.evaluate(() => document.documentElement.scrollWidth <= window.innerWidth)).toBe(true);
  const gallery = process.env.NAIM_TRAINING_GALLERY;
  if (gallery) {
    const { mkdir } = await import("node:fs/promises");
    await mkdir(gallery, { recursive:true });
    await page.screenshot({ path:`${gallery}/${testInfo.project.name}-library-header.png`, fullPage:true });
  }
});
