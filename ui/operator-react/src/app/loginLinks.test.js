import { describe, expect, it } from "vitest";
import {
  formatTimeLeft,
  loginLinkFailureMessage,
  loginLinkHoursError,
  loginLinkStatus,
  loginLinkTokenFromHash,
  loginLinkUsesError,
} from "./loginLinks.js";

const TOKEN = `naim_ll_${"ab".repeat(32)}`;
const NOW = Date.parse("2026-12-09T12:00:00Z");

describe("login links", () => {
  it("reads only a well-formed token from the fragment", () => {
    expect(loginLinkTokenFromHash(`#${TOKEN}`)).toBe(TOKEN);
    expect(loginLinkTokenFromHash(TOKEN)).toBe(TOKEN);
    expect(loginLinkTokenFromHash("#naim_ll_short")).toBe("");
    expect(loginLinkTokenFromHash(`#${TOKEN.toUpperCase()}`)).toBe("");
    expect(loginLinkTokenFromHash("")).toBe("");
  });

  it("checks the lifetime in hours and the number of uses", () => {
    expect(loginLinkHoursError("24")).toBe("");
    expect(loginLinkHoursError("1")).toBe("");
    expect(loginLinkHoursError("168")).toBe("");
    expect(loginLinkHoursError("0")).toMatch(/from 1 to 168/);
    expect(loginLinkHoursError("169")).toMatch(/from 1 to 168/);
    expect(loginLinkHoursError("2.5")).toMatch(/whole number/);
    expect(loginLinkUsesError("1")).toBe("");
    expect(loginLinkUsesError("101")).toMatch(/from 1 to 100/);
    expect(loginLinkUsesError("")).toMatch(/whole number/);
  });

  it("finds the status of a link", () => {
    const link = { expires_at: "2026-12-09T14:00:00Z", use_count: 0, max_uses: 1 };
    expect(loginLinkStatus(link, NOW)).toBe("active");
    expect(loginLinkStatus({ ...link, use_count: 1 }, NOW)).toBe("used_up");
    expect(loginLinkStatus({ ...link, expires_at: "2026-12-09 11:00:00" }, NOW)).toBe("expired");
  });

  it("shows the time that is left", () => {
    expect(formatTimeLeft("2026-12-09T14:30:00Z", NOW)).toBe("2 h 30 min left");
    expect(formatTimeLeft("2026-12-09T12:20:00Z", NOW)).toBe("20 min left");
    expect(formatTimeLeft("2026-12-12T13:00:00Z", NOW)).toBe("3 d 1 h left");
    expect(formatTimeLeft("2026-12-09T11:00:00Z", NOW)).toBe("expired");
  });

  it("does not tell which check of a link failed", () => {
    expect(loginLinkFailureMessage({ status: 403 })).toMatch(/expired, revoked, used up or not valid/);
    expect(loginLinkFailureMessage({ status: 429 })).toMatch(/Too many failed attempts/);
    expect(loginLinkFailureMessage({ status: 500, message: "boom" })).toBe("boom");
  });
});
