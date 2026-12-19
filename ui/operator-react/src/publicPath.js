function normalizeBasePath(value) {
  const raw = String(value || "/").trim();
  if (!raw || raw === "/") {
    return "";
  }
  const withLeadingSlash = raw.startsWith("/") ? raw : `/${raw}`;
  return withLeadingSlash.replace(/\/+$/, "");
}

export const APP_BASE_PATH = normalizeBasePath(import.meta.env.BASE_URL);

export function publicPath(path) {
  const raw = String(path || "");
  if (!raw || /^[a-z][a-z0-9+.-]*:\/\//i.test(raw)) {
    return raw;
  }
  const normalized = raw.startsWith("/") ? raw : `/${raw}`;
  if (!APP_BASE_PATH) {
    return normalized;
  }
  if (normalized === APP_BASE_PATH || normalized.startsWith(`${APP_BASE_PATH}/`)) {
    return normalized;
  }
  return `${APP_BASE_PATH}${normalized}`;
}

// The address of a page of this Web UI in the open browser.
export function pageUrl(path) {
  return `${window.location.origin}${publicPath(path)}`;
}

export function stripPublicBasePath(pathname) {
  const normalized = String(pathname || "/");
  if (!APP_BASE_PATH) {
    return normalized || "/";
  }
  if (normalized === APP_BASE_PATH) {
    return "/";
  }
  if (normalized.startsWith(`${APP_BASE_PATH}/`)) {
    return normalized.slice(APP_BASE_PATH.length) || "/";
  }
  return normalized || "/";
}
