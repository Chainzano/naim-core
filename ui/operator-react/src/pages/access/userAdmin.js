import { formatTimestamp } from "../../app/format.js";

export const USER_ROLES = [
  { value: "admin", label: "Administrator" },
  { value: "training_operator", label: "Training operator" },
  { value: "user", label: "User" },
];

export function roleLabel(role) {
  return USER_ROLES.find((item) => item.value === role)?.label || role || "n/a";
}

export function usersPath(userId = "", suffix = "") {
  const base = "/api/v1/auth/users";
  if (userId === "") {
    return base;
  }
  const userPath = `${base}/${encodeURIComponent(userId)}`;
  return suffix ? `${userPath}/${suffix}` : userPath;
}

// The controller writes SQL timestamps in UTC without a zone ("2026-11-20 10:00:00").
// Safari cannot parse that text, and other browsers read it as local time.
export function parseUtcTimestamp(value) {
  if (!value) {
    return null;
  }
  const text = String(value).trim();
  const iso = /^\d{4}-\d{2}-\d{2} \d{2}:\d{2}/.test(text) ? `${text.replace(" ", "T")}Z` : text;
  const date = new Date(iso);
  return Number.isNaN(date.getTime()) ? null : date;
}

export function formatUtcTimestamp(value) {
  const date = parseUtcTimestamp(value);
  return date ? formatTimestamp(date) : formatTimestamp(value);
}

export function inviteState(invite, now = Date.now()) {
  if (invite?.revoked_at) {
    return "revoked";
  }
  if (invite?.used_at) {
    return "used";
  }
  const expires = parseUtcTimestamp(invite?.expires_at);
  if (expires && expires.getTime() < now) {
    return "expired";
  }
  return "active";
}

export function inviteKindLabel(kind) {
  return kind === "recovery" ? "Recovery" : "Registration";
}

// Error texts for the user administration API. The controller sends a status code
// in `payload.status`; the UI tells the operator what to do next.
export function userAdminErrorMessage(error) {
  const code = error?.payload?.status;
  if (error?.status === 409 && code === "last_administrator") {
    return "At least one active administrator is necessary. Give the administrator role to a different user first.";
  }
  if (error?.status === 409 && code === "user_disabled") {
    return "Enable the user before you create a recovery link.";
  }
  if (error?.status === 404) {
    return "The item does not exist. Refresh the list.";
  }
  return error?.message || String(error);
}

// The session id is the stored token hash. It cannot authenticate, but a short
// form is easier to read.
export function shortId(value, length = 12) {
  const text = String(value || "");
  return text.length > length ? `${text.slice(0, length)}…` : text;
}
