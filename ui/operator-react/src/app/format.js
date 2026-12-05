

export function formatTimestamp(value) {
  if (!value) {
    return "n/a";
  }
  const date = new Date(value);
  if (Number.isNaN(date.getTime())) {
    return value;
  }
  const pad = (part) => String(part).padStart(2, "0");
  return [
    pad(date.getDate()),
    pad(date.getMonth() + 1),
    date.getFullYear(),
  ].join("/") + ` ${pad(date.getHours())}:${pad(date.getMinutes())}:${pad(date.getSeconds())}`;
}

export function formatTimeOfDay(value) {
  if (!value) {
    return "--:--";
  }
  const date = new Date(value);
  if (Number.isNaN(date.getTime())) {
    return value;
  }
  const pad = (part) => String(part).padStart(2, "0");
  return `${pad(date.getHours())}:${pad(date.getMinutes())}:${pad(date.getSeconds())}`;
}

export function yesNo(value) {
  if (value === null || value === undefined) {
    return "n/a";
  }
  return value ? "yes" : "no";
}

export function formatMilliseconds(value, fractionDigits = 0) {
  if (value === null || value === undefined || value === "") {
    return "n/a";
  }
  const amount = Number(value);
  if (!Number.isFinite(amount)) {
    return "n/a";
  }
  return `${amount.toFixed(fractionDigits)} ms`;
}

export function compactBytes(value) {
  if (value === null || value === undefined || Number.isNaN(value)) {
    return "n/a";
  }
  const units = ["B", "KB", "MB", "GB", "TB"];
  let amount = value;
  let unitIndex = 0;
  while (amount >= 1024 && unitIndex < units.length - 1) {
    amount /= 1024;
    unitIndex += 1;
  }
  return `${amount.toFixed(amount >= 10 || unitIndex === 0 ? 0 : 1)} ${units[unitIndex]}`;
}

export function parseLineSeparatedValues(value) {
  return String(value || "")
    .split(/\r?\n/)
    .map((item) => item.trim())
    .filter(Boolean);
}

export function renderLineSeparatedValues(values) {
  return Array.isArray(values) ? values.join("\n") : "";
}

export function formatDashboardBytesMbGb(value) {
  const numeric = Number(value);
  if (!Number.isFinite(numeric)) {
    return "n/a";
  }
  const oneGb = 1024 ** 3;
  if (numeric >= oneGb) {
    return `${(numeric / oneGb).toFixed(1)} GB`;
  }
  return `${Math.round(numeric / (1024 ** 2))} MB`;
}

export function formatDashboardMegabytesMbGb(value) {
  const numeric = Number(value);
  if (!Number.isFinite(numeric)) {
    return "n/a";
  }
  if (numeric >= 1024) {
    return `${(numeric / 1024).toFixed(1)} GB`;
  }
  return `${Math.round(numeric)} MB`;
}

export function formatChartGigabytesFromBytes(value) {
  const numeric = Number(value);
  if (!Number.isFinite(numeric)) {
    return "n/a";
  }
  return `${(numeric / (1024 ** 3)).toFixed(2)} GB`;
}

export function formatChartGigabytesFromMegabytes(value) {
  const numeric = Number(value);
  if (!Number.isFinite(numeric)) {
    return "n/a";
  }
  return `${(numeric / 1024).toFixed(2)} GB`;
}

export function formatBytesPerSecond(value) {
  const numeric = Number(value);
  if (!Number.isFinite(numeric) || numeric < 0) {
    return "n/a";
  }
  return `${compactBytes(numeric)}/s`;
}

export function latestRatePerSecond(history) {
  if (!Array.isArray(history) || history.length < 2) {
    return null;
  }
  const lastPoint = history[history.length - 1];
  const previousPoint = history[history.length - 2];
  const deltaSeconds = (Number(lastPoint?.ts) - Number(previousPoint?.ts)) / 1000;
  const deltaValue = Number(lastPoint?.value) - Number(previousPoint?.value);
  if (!Number.isFinite(deltaSeconds) || deltaSeconds <= 0) {
    return null;
  }
  if (!Number.isFinite(deltaValue) || deltaValue < 0) {
    return null;
  }
  return deltaValue / deltaSeconds;
}

export function formatTemperature(value) {
  if (value === null || value === undefined || Number.isNaN(value)) {
    return "n/a";
  }
  return `${Math.round(Number(value))} °C`;
}
