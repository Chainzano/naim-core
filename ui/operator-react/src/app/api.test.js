import { afterEach, describe, expect, it, vi } from "vitest";

import { fetchJson, onUnauthorized, reportUnauthorized } from "./api.js";

function answer(status, payload) {
  return Promise.resolve(new Response(JSON.stringify(payload), { status, headers: { "Content-Type": "application/json" } }));
}

describe("the end of the session", () => {
  afterEach(() => {
    vi.unstubAllGlobals();
  });

  it("a 401 calls the registered handler", () => {
    const handler = vi.fn();
    const stop = onUnauthorized(handler);
    reportUnauthorized(401, { status: "unauthorized" });
    reportUnauthorized(403, { status: "forbidden" });
    reportUnauthorized(200, {});
    expect(handler).toHaveBeenCalledTimes(1);
    stop();
    reportUnauthorized(401, {});
    expect(handler).toHaveBeenCalledTimes(1);
  });

  it("a wrong Hugging Face token is not the end of the session", () => {
    const handler = vi.fn();
    const stop = onUnauthorized(handler);
    reportUnauthorized(401, { status: "authentication_failed" });
    expect(handler).not.toHaveBeenCalled();
    stop();
  });

  it("fetchJson reports a 401 and still throws the error", async () => {
    const handler = vi.fn();
    const stop = onUnauthorized(handler);
    vi.stubGlobal("fetch", vi.fn(() => answer(401, { status: "unauthorized", message: "session expired" })));
    await expect(fetchJson("/api/v1/planes")).rejects.toMatchObject({ status: 401, message: "session expired" });
    expect(handler).toHaveBeenCalledTimes(1);
    stop();
  });

  it("a stop of an old handler does not remove a newer one", () => {
    const first = vi.fn();
    const second = vi.fn();
    const stopFirst = onUnauthorized(first);
    const stopSecond = onUnauthorized(second);
    stopFirst();
    reportUnauthorized(401, {});
    expect(first).not.toHaveBeenCalled();
    expect(second).toHaveBeenCalledTimes(1);
    stopSecond();
  });
});
