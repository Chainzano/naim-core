import { afterEach, describe, expect, it, vi } from "vitest";
import { HttpError, fetchJson, httpErrorMessage } from "../../app/api.js";
import {
  inviteState,
  parseUtcTimestamp,
  roleLabel,
  shortId,
  userAdminErrorMessage,
  usersPath,
} from "./userAdmin.js";

describe("user administration helpers", () => {
  it("builds the user administration paths", () => {
    expect(usersPath()).toBe("/api/v1/auth/users");
    expect(usersPath(7)).toBe("/api/v1/auth/users/7");
    expect(usersPath(7, "sessions")).toBe("/api/v1/auth/users/7/sessions");
    expect(usersPath(7, "recovery-invite")).toBe("/api/v1/auth/users/7/recovery-invite");
  });

  it("reads controller SQL timestamps as UTC", () => {
    expect(parseUtcTimestamp("2026-11-20 10:00:00").toISOString()).toBe("2026-11-20T10:00:00.000Z");
    expect(parseUtcTimestamp("2026-11-20T10:00:00Z").toISOString()).toBe("2026-11-20T10:00:00.000Z");
    expect(parseUtcTimestamp(null)).toBeNull();
    expect(parseUtcTimestamp("not a time")).toBeNull();
  });

  it("gives the state of an invite", () => {
    const now = Date.parse("2026-11-20T10:00:00Z");
    expect(inviteState({ expires_at: "2026-11-20 11:00:00" }, now)).toBe("active");
    expect(inviteState({ expires_at: "2026-11-20 09:00:00" }, now)).toBe("expired");
    expect(inviteState({ expires_at: "2026-11-20 11:00:00", used_at: "2026-11-20 09:30:00" }, now)).toBe("used");
    expect(inviteState({ expires_at: "2026-11-20 11:00:00", revoked_at: "2026-11-20 09:30:00" }, now)).toBe("revoked");
  });

  it("tells the operator what to do after a refused change", () => {
    expect(userAdminErrorMessage(new HttpError(409, "x", { status: "last_administrator" })))
      .toMatch(/At least one active administrator/);
    expect(userAdminErrorMessage(new HttpError(409, "x", { status: "user_disabled" })))
      .toMatch(/Enable the user/);
    expect(userAdminErrorMessage(new HttpError(404, "x", { status: "not_found" }))).toMatch(/Refresh/);
    expect(userAdminErrorMessage(new HttpError(400, "role must be admin", {}))).toBe("role must be admin");
  });

  it("labels roles and shortens identifiers", () => {
    expect(roleLabel("training_operator")).toBe("Training operator");
    expect(roleLabel("other")).toBe("other");
    expect(shortId("abcdefabcdefabcdef")).toBe("abcdefabcdef…");
    expect(shortId("abc")).toBe("abc");
  });
});

describe("HTTP errors", () => {
  afterEach(() => {
    vi.unstubAllGlobals();
  });

  it("shows a 403 as a missing permission", () => {
    expect(httpErrorMessage(403, { status: "forbidden" })).toBe("Permission denied for this action.");
    expect(httpErrorMessage(403, { status: "forbidden", message: "administrator browser session required" }))
      .toBe("Permission denied: administrator browser session required");
    expect(httpErrorMessage(401, { status: "unauthorized" })).toBe("unauthorized");
    expect(httpErrorMessage(500, {}, "Internal Server Error")).toBe("Internal Server Error");
  });

  it("keeps the status of a refused request", async () => {
    vi.stubGlobal("fetch", vi.fn(async () => new Response(
      JSON.stringify({ status: "forbidden" }),
      { status: 403, headers: { "Content-Type": "application/json" } },
    )));
    const error = await fetchJson("/api/v1/auth/users").catch((value) => value);
    expect(error).toBeInstanceOf(HttpError);
    expect(error.status).toBe(403);
    expect(error.message).toBe("Permission denied for this action.");
  });
});
