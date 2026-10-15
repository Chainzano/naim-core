import axe from "axe-core";
import { expect, test } from "@playwright/test";

const views = [
  ["dashboard", "Fleet overview"],
  ["planes", "Plane registry"],
  ["models", "Model Library"],
  ["knowledge-vault", "Canonical Knowledge Vault"],
  ["protocols", "Protocol Registry"],
  ["skills-factory", "Global skill catalog"],
  ["access", "User profile"],
  ["user-storage", "SSH identities"],
  ["settings", "Hugging Face"],
];

async function installApiFixtures(page) {
  await page.route("**/api/v1/**", async (route) => {
    const path = new URL(route.request().url()).pathname;
    const json = (payload) =>
      route.fulfill({
        status: 200,
        contentType: "application/json",
        body: JSON.stringify(payload),
      });

    if (path.endsWith("/events/stream") || path.endsWith("/live/stream")) {
      return route.fulfill({ status: 200, contentType: "text/event-stream", body: "" });
    }
    if (path.endsWith("/me/notifications/email")) return json({ email: "", configured: false, enabled: false, transport_ready: true, event_types: ["*"], severities: ["error", "critical"], recoveries: true });
    if (path.endsWith("/me/notifications/email/catalog")) return json({ items: [{ id: "host-assignment.failed", category: "host-assignment", type: "failed" }] });
    if (path.endsWith("/me/notifications/email/deliveries")) return json({ items: [] });
    if (path.endsWith("/auth/state")) {
      return json({
        authenticated: true,
        setup_required: false,
        user: { username: "ui-audit", role: "admin" },
      });
    }
    if (path.endsWith("/dashboard")) {
      return json({
        plane: { total: 0 },
        runtime: { ready_nodes: 0 },
        rollout: { total_actions: 0 },
        alerts: { total: 0 },
        peer_links: { items: [], summary: { total: 0, direct: 0, partial: 0, stale: 0 } },
      });
    }
    if (path.endsWith("/knowledge-vault/graph-neighborhood")) {
      return json({ nodes: [], edges: [], warnings: [] });
    }
    if (path.endsWith("/knowledge-vault/search")) return json({ results: [] });
    if (path.endsWith("/host-observations")) return json({ observations: [] });
    if (path.endsWith("/model-library") || path.endsWith("/model-library/jobs")) {
      return json({ items: [], roots: [], nodes: [], jobs: [] });
    }
    if (path.endsWith("/model-library/huggingface-auth")) {
      return json({ connected: false, username: "" });
    }
    return json({ items: [], nodes: [], groups: [], skills: [] });
  });
}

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
  await page.goto("/?page=settings");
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
  await page.goto("/?page=settings");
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

test("all operator views stay within the viewport and expose connected controls", async ({ page }) => {
  const runtimeErrors = collectRuntimeErrors(page);
  await installApiFixtures(page);
  for (const [view, heading] of views) {
    await test.step(view, async () => {
      await page.goto(`/?page=${view}`);
      await expect(page.getByRole("heading", { name: heading })).toBeVisible();
      if (view === "knowledge-vault") {
        await expect(
          page.locator(".knowledge-cube-graph canvas").or(page.getByTestId("knowledge-graph-fallback")),
        ).toBeVisible();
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
  for (const [view, heading] of views) {
    await test.step(view, async () => {
      await page.goto(`/?page=${view}`);
      await expect(page.getByRole("heading", { name: heading })).toBeVisible();
      if (view === "knowledge-vault") {
        await expect(
          page.locator(".knowledge-cube-graph canvas").or(page.getByTestId("knowledge-graph-fallback")),
        ).toBeVisible();
      }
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
    if(route.request().method() === "PUT") { const input=route.request().postDataJSON(); settings={...settings,...input,enabled:input.enabled ?? !settings.configured,configured:true}; }
    await route.fulfill({contentType:"application/json",body:JSON.stringify(settings)});
  });
  await page.goto("/?page=settings");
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
