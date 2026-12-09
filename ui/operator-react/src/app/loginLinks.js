import { parseUtcTimestamp } from "../pages/access/userAdmin.js";

// The page that a login link opens. The token is in the URL fragment, so the
// browser does not send it to the server, to proxies or in the Referer header.
export const LOGIN_LINK_PATH = "/login-link";
export const LOGIN_LINK_MIN_HOURS = 1;
export const LOGIN_LINK_MAX_HOURS = 168;
export const LOGIN_LINK_DEFAULT_HOURS = 24;
export const LOGIN_LINK_MAX_USES = 100;
export const LOGIN_LINKS_API = "/api/v1/auth/login-links";

const TOKEN_PATTERN = /^naim_ll_[0-9a-f]{64}$/;

export function loginLinkTokenFromHash(hash) {
  const value = String(hash || "").replace(/^#/, "").trim();
  return TOKEN_PATTERN.test(value) ? value : "";
}

function integerError(value, min, max, name) {
  const text = String(value ?? "").trim();
  if (!/^\d+$/.test(text)) {
    return `${name} must be a whole number.`;
  }
  const number = Number(text);
  return number < min || number > max ? `${name} must be from ${min} to ${max}.` : "";
}

export function loginLinkHoursError(value) {
  return integerError(value, LOGIN_LINK_MIN_HOURS, LOGIN_LINK_MAX_HOURS, "Hours");
}

export function loginLinkUsesError(value) {
  return integerError(value, 1, LOGIN_LINK_MAX_USES, "Uses");
}

export function loginLinkStatus(link, now = Date.now()) {
  const expires = parseUtcTimestamp(link?.expires_at);
  if (expires && expires.getTime() <= now) {
    return "expired";
  }
  return Number(link?.use_count) >= Number(link?.max_uses) ? "used_up" : "active";
}

export const LOGIN_LINK_STATUS = {
  active: { label: "active", tag: "is-healthy" },
  used_up: { label: "used up", tag: "is-warning" },
  expired: { label: "expired", tag: "is-critical" },
};

export function formatTimeLeft(expiresAt, now = Date.now()) {
  const expires = parseUtcTimestamp(expiresAt);
  if (!expires) {
    return "";
  }
  const minutes = Math.floor((expires.getTime() - now) / 60_000);
  if (minutes <= 0) {
    return "expired";
  }
  const hours = Math.floor(minutes / 60);
  const rest = minutes % 60;
  if (hours >= 24) {
    return `${Math.floor(hours / 24)} d ${hours % 24} h left`;
  }
  return hours > 0 ? `${hours} h ${rest} min left` : `${rest} min left`;
}

// The message of a failed sign-in with a link. The answer never tells which
// check failed, so a wrong token and a used link look the same.
export function loginLinkFailureMessage(error) {
  if (error?.status === 429) {
    return "Too many failed attempts from this network. Try again in 15 minutes.";
  }
  if (error?.status === 403 || error?.status === 400) {
    return "This login link is expired, revoked, used up or not valid. Ask the owner for a new link.";
  }
  return error?.message || "The sign-in with the login link failed.";
}
