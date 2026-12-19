

export const REFRESH_DEBOUNCE_MS = 350;

export const AUTO_REFRESH_MS = 5000;

export const FLEET_REFRESH_MS = 2000;

export const MODEL_LIBRARY_ACTIVE_POLL_MS = 1000;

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
  // JSON Schema and templates of the controller. `schemaMissing` is true for
  // a controller that does not have them.
  schema: null,
  schemaMissing: false,
  templates: {},
  // The desired state v2 in the form, and the stored one. A save of a stored
  // plane sends only the changes between them (see formPatch.js).
  state: null,
  storedState: null,
  // The generation of the stored plane. The controller refuses a save if the
  // plane has another one.
  generation: null,
  // Planes of the other modes and values that the present engine or switch
  // does not permit. They come back when the operator returns.
  modes: {},
  dropped: [],
  // JSON of a plane with desired state v1.
  text: "",
  // Messages of the last check by the controller.
  serverErrors: [],
  warnings: [],
  showValidation: false,
  busy: false,
  error: "",
};
