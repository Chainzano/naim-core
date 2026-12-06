import { publicPath } from "../publicPath.js";

export class HttpError extends Error {
  constructor(status, message, payload) {
    super(message);
    this.name = "HttpError";
    this.status = status;
    this.payload = payload;
  }
}

// A 403 means that the credential is valid but does not have the permission for the
// route. It is not a sign-out, so the message tells that the permission is missing.
export function httpErrorMessage(status, payload, statusText = "") {
  const detail = payload?.error?.message || payload?.message || "";
  if (status === 403) {
    return detail ? `Permission denied: ${detail}` : "Permission denied for this action.";
  }
  return detail || payload?.status || statusText;
}

// A 401 from the controller means that the session is gone (it expired, or
// the user signed out in another tab). The operator state registers one
// handler that signs out at once and shows the sign-in page.
let unauthorizedHandler = null;

export function onUnauthorized(handler) {
  unauthorizedHandler = handler;
  return () => {
    if (unauthorizedHandler === handler) {
      unauthorizedHandler = null;
    }
  };
}

export function reportUnauthorized(status, payload) {
  // A wrong Hugging Face token also gets 401. It is not a sign-out.
  if (status === 401 && payload?.status !== "authentication_failed") {
    unauthorizedHandler?.();
  }
}

export function fetchJson(path, init = {}) {
  // Every string body in this UI is JSON; the controller rejects other types.
  const jsonBody = typeof init.body === "string" ? { "Content-Type": "application/json" } : {};
  return fetch(publicPath(path), {
    ...init,
    headers: {
      Accept: "application/json",
      ...jsonBody,
      ...(init.headers || {}),
    },
  }).then(async (response) => {
    const payload = await response.json().catch(() => ({}));
    if (!response.ok) {
      reportUnauthorized(response.status, payload);
      throw new HttpError(
        response.status,
        httpErrorMessage(response.status, payload, response.statusText),
        payload,
      );
    }
    return payload;
  });
}

export function delay(ms) {
  return new Promise((resolve) => {
    window.setTimeout(resolve, ms);
  });
}

export function planePath(planeName, suffix = "") {
  const encoded = encodeURIComponent(planeName);
  const path = suffix
    ? `/api/v1/planes/${encoded}/${suffix}`
    : `/api/v1/planes/${encoded}`;
  return publicPath(path);
}

export function modelLibraryPath(suffix = "") {
  return publicPath(suffix ? `/api/v1/model-library/${suffix}` : "/api/v1/model-library");
}

export function modelLibraryJobsPath() {
  return publicPath("/api/v1/model-library/jobs");
}

export function trainingPath(suffix = "") {
  return publicPath(suffix ? `/api/v1/training/${suffix}` : "/api/v1/training/jobs");
}

export function knowledgeVaultPath(suffix = "") {
  return publicPath(
    suffix ? `/api/v1/knowledge-vault/${suffix}` : "/api/v1/knowledge-vault/status",
  );
}

export function planeKnowledgeVaultPath(planeName, suffix = "") {
  return planePath(planeName, `knowledge-vault/${suffix}`);
}

export function hostdHostsPath(nodeName = "") {
  return queryPath("/api/v1/hostd/hosts", { node: nodeName });
}

export function skillsFactoryPath(suffix = "") {
  return publicPath(suffix ? `/api/v1/skills-factory/${suffix}` : "/api/v1/skills-factory");
}

// Path of one skill, or of one version of the skill, in the Skills Factory.
export function skillsFactorySkillPath(skillId, version = 0, suffix = "") {
  const parts = [encodeURIComponent(skillId)];
  if (version > 0) {
    parts.push("versions", String(version));
  }
  if (suffix) {
    parts.push(suffix);
  }
  return skillsFactoryPath(parts.join("/"));
}

export function userStoragePath(suffix = "") {
  return publicPath(suffix ? `/api/v1/user-storage/${suffix}` : "/api/v1/user-storage");
}

export function interactionPath(planeName, suffix) {
  return planePath(planeName, `interaction/${suffix}`);
}

export function skillsPath(planeName, suffix = "") {
  return suffix ? planePath(planeName, `skills/${suffix}`) : planePath(planeName, "skills");
}

export function queryPath(path, query) {
  const params = new URLSearchParams();
  for (const [key, value] of Object.entries(query)) {
    if (value !== undefined && value !== null && value !== "") {
      params.set(key, String(value));
    }
  }
  const rendered = params.toString();
  const renderedPath = publicPath(path);
  return rendered ? `${renderedPath}?${rendered}` : renderedPath;
}

export function parseEventStreamChunk(chunk) {
  const lines = chunk.split("\n");
  let event = "message";
  const data = [];
  for (const line of lines) {
    if (line.startsWith("event:")) {
      event = line.slice(6).trim();
    } else if (line.startsWith("data:")) {
      data.push(line.slice(5).trimStart());
    }
  }
  return { event, data: data.join("\n") };
}

export async function consumeEventStream(response, onFrame) {
  const reader = response.body?.getReader();
  if (!reader) {
    throw new Error("Streaming response body is unavailable.");
  }
  const decoder = new TextDecoder();
  let buffer = "";
  while (true) {
    const { done, value } = await reader.read();
    if (done) {
      break;
    }
    buffer += decoder.decode(value, { stream: true });
    let boundary = buffer.indexOf("\n\n");
    while (boundary !== -1) {
      const frame = buffer.slice(0, boundary);
      buffer = buffer.slice(boundary + 2);
      if (frame.trim()) {
        onFrame(parseEventStreamChunk(frame));
      }
      boundary = buffer.indexOf("\n\n");
    }
  }
  buffer += decoder.decode();
  if (buffer.trim()) {
    onFrame(parseEventStreamChunk(buffer));
  }
}
