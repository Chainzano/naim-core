

export const REFRESH_DEBOUNCE_MS = 350;

export const AUTO_REFRESH_MS = 5000;

export const FLEET_REFRESH_MS = 2000;

export const MODEL_LIBRARY_ACTIVE_POLL_MS = 1000;
// A node reports a queued model delete in some seconds.
export const MODEL_LIBRARY_DELETE_POLL_MS = 2000;
export const MODEL_LIBRARY_DELETE_POLL_ATTEMPTS = 15;

export const MODEL_LIBRARY_BACKGROUND_POLL_MS = 10000;

export const EVENT_LIMIT = 24;

export const REFRESH_EVENT_NAMES = [
  "host-observation.reported",
  "host-registry.provisioned",
  "host-registry.registered",
  "host-registry.revoked",
  "host-registry.rotated-key",
  "host-registry.reset-onboarding",
  "host-registry.session-opened",
  "host-registry.storage-role-updated",
  "host-assignment.applied",
  "host-assignment.failed",
  "model-library.downloaded",
];

export const MODEL_LIBRARY_PAGE_SIZE = 24;

export const MODEL_LIBRARY_JOB_PAGE_SIZE = 8;

export const METRIC_HISTORY_MAX_POINTS = 72;

export const CHAT_LANGUAGE_OPTIONS = [
  { value: "en", label: "English" },
  { value: "es", label: "Español" },
  { value: "pt", label: "Português" },
  { value: "zh", label: "中文" },
];

export const EMPTY_PLANE_DIALOG = {
  open: false,
  mode: "new",
  planeName: "",
  planeState: "",
  text: "",
  form: null,
  // Edit of a stored plane: the stored desired state and the form output when
  // the editor opened. A save sends only the form changes (see formPatch.js).
  storedState: null,
  formBaseState: null,
  originalSkillsEnabled: false,
  showValidation: false,
  busy: false,
  error: "",
};
