import { startAuthentication, startRegistration } from "@simplewebauthn/browser";
import { startTransition, useEffect, useRef, useState } from "react";
import { useLocation, useNavigate } from "react-router";
import { DELEGATION_DISABLED_REPROBE_MS, DELEGATION_TASKS_PATH, delegationPollMs } from "../delegation.js";
import { areKnowledgeGraphsEqual, normalizeKnowledgeResults, summarizeKnowledgeGraph } from "../knowledgeVault.js";
import { MODEL_LIBRARY_GGUF_QUANTIZATIONS, countModelsUsedByRunningPlanes, defaultModelDownloadTarget, detectModelSourceFormat, eligibleModelStorageNodes, formatModelLibraryDisplayName, normalizeModelDownloadSourceUrls, normalizeModelLibraryItemQuantization, normalizeModelLibraryJobKind } from "../modelLibrary.js";
import { formatPlaneDashboardSkillsSummary } from "../planeSkills.js";
import { buildHostNodeOptions, chooseDefaultPlaneNode } from "../planeEditor/formHelpers.js";
import { buildMergePatch, toRequestJson } from "../planeEditor/formPatch.js";
import { isDesiredStateV2, newPlaneState } from "../planeEditor/planeState.js";
import { publicPath } from "../publicPath.js";
import { buildSkillsFactoryGroupTree, collectSkillsFactoryTreePaths, formatSkillGroupPath, isBuiltinSkillsFactoryGroupPath } from "../skillsFactory.js";
import { hostObservationItemsFromPayload, mergeTelemetryIntoObservationPayload } from "../telemetryHostObservations.js";
import { applyTelemetrySnapshotMetadata, createTelemetryStore, enrichTelemetryFrames, reduceTelemetryStore, selectTelemetryFrames, updateTelemetryBrowserLatency } from "../telemetryStore.js";
import { buildTelemetryBrowserLatency, latestTelemetryFramesByNode, maxTelemetryReceiveDelayMs, parseTelemetryEventPayload, telemetryFramesFromSnapshot } from "../telemetryStreamClient.js";
import { consumeEventStream, delay, fetchJson, hostdHostsPath, interactionPath, knowledgeVaultPath, modelLibraryJobsPath, modelLibraryPath, onUnauthorized, planeKnowledgeVaultPath, planePath, queryPath, reportUnauthorized, skillsFactoryPath, skillsPath, trainingPath, userStoragePath } from "./api.js";
import { AUTO_REFRESH_MS, EMPTY_PLANE_DIALOG, EVENT_LIMIT, FLEET_REFRESH_MS, MODEL_LIBRARY_ACTIVE_POLL_MS, MODEL_LIBRARY_BACKGROUND_POLL_MS, MODEL_LIBRARY_JOB_PAGE_SIZE, MODEL_LIBRARY_PAGE_SIZE, REFRESH_DEBOUNCE_MS, REFRESH_EVENT_NAMES } from "./constants.js";
import { parseLineSeparatedValues, renderLineSeparatedValues } from "./format.js";
import { isActiveModelDeletion, isModelLibraryBaseGguf, isModelLibraryVllmModelDirectory, modelLibraryQuantizationOptionsForItem } from "./modelLibraryView.js";
import { buildPeerLinksFromHostRegistry, hostRegistryNodeName, peerLinkState, splitPeerLinksByRegisteredHosts, summarizePeerLinks, uniquePeerLinks } from "./nodesView.js";
import { buildChatEnrichmentMeta, buildEmptySkillBindingForm, buildOperationProgressModel, normalizeAllowedEffects, deriveObservedRuntime, formatInstanceRoleSummary, isRoutineEvent, knowledgeContextPolicyFromDesiredState, normalizeChatLanguage, observedInstancesForObservation, planeDisplayState, planeDisplayStateClass, planeLinksFromDesiredState, selectedKnowledgeIdsFromDesiredState, sortInstances, supportedChatLanguageOptions } from "./planeView.js";
import { MODELS_TABS, nodeNameFromPath, pageKeyFromPath, pagePath, planeEditorPath, planeNameFromPath, planePagePath, settingsSectionFromPath } from "./routes.js";
import { useFeedback } from "./feedback.jsx";
import { appendMetricHistory, buildPlaneMetricSamples, buildServerMetricSamples, summarizeGlobalObservations } from "./telemetry.js";

// Shared operator state, data loading and actions for all pages.
export function useOperatorState() {
  const [navigationCollapsed, setNavigationCollapsed] = useState(() => {
    try { return window.localStorage.getItem("naim.navigation.collapsed") === "1"; }
    catch { return false; }
  });
  useEffect(() => {
    try { window.localStorage.setItem("naim.navigation.collapsed", navigationCollapsed ? "1" : "0"); }
    catch { /* Navigation also works when browser storage is unavailable. */ }
  }, [navigationCollapsed]);
  const location = useLocation();
  const navigate = useNavigate();
  const { act, confirm, prompt, showSuccess, showError } = useFeedback();
  const appPathname = location.pathname;
  const routeSearch = new URLSearchParams(location.search);
  const routePlane = planeNameFromPath(location.pathname);
  const initialPlane = routePlane;
  const selectedPage = pageKeyFromPath(location.pathname);
  const settingsSection = settingsSectionFromPath(location.pathname);
  const initialInviteToken = appPathname.startsWith("/register/")
    ? decodeURIComponent(appPathname.slice("/register/".length))
    : "";
  const [planes, setPlanes] = useState([]);
  const [planesLoaded, setPlanesLoaded] = useState(false);
  // Delegated task journal (see src/delegation.js). null = feature state
  // unknown; a 404 means the controller was built without delegation and is
  // cached with a daily re-probe (delegation.js constants).
  const [delegationTasks, setDelegationTasks] = useState(null);
  const [delegationEnabled, setDelegationEnabled] = useState(null);
  const delegationDisabledAtRef = useRef(0);
  const delegationRequestRef = useRef(0);
  async function loadDelegationTasks() {
    // A 404 means the controller was built without delegation. Cache that
    // and re-probe at most once a day (delegation.js constants).
    if (
      delegationDisabledAtRef.current > 0 &&
      Date.now() - delegationDisabledAtRef.current <
        DELEGATION_DISABLED_REPROBE_MS
    ) {
      return;
    }
    const requestNumber = ++delegationRequestRef.current;
    try {
      const payload = await fetchJson(DELEGATION_TASKS_PATH);
      if (requestNumber !== delegationRequestRef.current) {
        return;
      }
      delegationDisabledAtRef.current = 0;
      setDelegationEnabled(true);
      setDelegationTasks(Array.isArray(payload.tasks) ? payload.tasks : []);
    } catch (error) {
      if (requestNumber !== delegationRequestRef.current) {
        return;
      }
      if (error?.status === 404) {
        delegationDisabledAtRef.current = Date.now();
        setDelegationEnabled(false);
      }
      // Other failures keep the last known journal; the next poll retries.
    }
  }
  const delegationTasksRef = useRef(null);
  useEffect(() => {
    delegationTasksRef.current = delegationTasks;
  }, [delegationTasks]);
  // Poll the journal: fast while tasks are in flight, slow when idle.
  useEffect(() => {
    if (delegationEnabled === false) {
      return undefined;
    }
    let stopped = false;
    let timer = null;
    async function loop() {
      while (!stopped) {
        await loadDelegationTasks();
        if (stopped) {
          return;
        }
        const delay = delegationPollMs(delegationTasksRef.current);
        await new Promise((resolve) => {
          timer = window.setTimeout(resolve, delay);
        });
      }
    }
    loop();
    return () => {
      stopped = true;
      window.clearTimeout(timer);
    };
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [delegationEnabled]);
  // Re-probe once a day after a disabled (404) controller.
  useEffect(() => {
    if (delegationEnabled !== false) {
      return undefined;
    }
    const timer = window.setTimeout(() => {
      delegationDisabledAtRef.current = 0;
      setDelegationEnabled((current) => (current === false ? null : current));
    }, DELEGATION_DISABLED_REPROBE_MS);
    return () => window.clearTimeout(timer);
  }, [delegationEnabled]);
  const [selectedPlane, setSelectedPlane] = useState(initialPlane);
  const [authState, setAuthState] = useState({
    loading: true,
    authenticated: false,
    setupRequired: false,
    user: null,
    loginLink: null,
  });
  const [authMode, setAuthMode] = useState(initialInviteToken ? "register" : "login");
  const [authBusy, setAuthBusy] = useState(false);
  const [authError, setAuthError] = useState("");
  const [authForm, setAuthForm] = useState({
    username: "",
    inviteToken: initialInviteToken,
  });
  // The invite of the registration page: null before the lookup, then
  // { valid, kind, username }. A recovery invite names its user.
  const [inviteLookup, setInviteLookup] = useState(null);
  const [sshKeys, setSshKeys] = useState([]);
  const [userStorage, setUserStorage] = useState({ items: [], authLog: [], search: "" });
  const [accessBusy, setAccessBusy] = useState("");
  const [accessError, setAccessError] = useState("");
  const [sshKeyForm, setSshKeyForm] = useState({
    label: "",
    publicKey: "",
  });
  const [userStorageForm, setUserStorageForm] = useState({
    name: "",
    publicKey: "",
  });
  const [planeDetail, setPlaneDetail] = useState(null);
  const [dashboard, setDashboard] = useState(null);
  const [hostObservations, setHostObservations] = useState(null);
  const [globalHostObservations, setGlobalHostObservations] = useState(null);
  const [telemetryHealthy, setTelemetryHealthy] = useState(false);
  const [telemetryBrowserLatency, setTelemetryBrowserLatency] = useState(
    createTelemetryStore().browserLatency,
  );
  const [hostdHosts, setHostdHosts] = useState([]);
  const selectedHostNodeName = nodeNameFromPath(location.pathname);
  const [diskState, setDiskState] = useState(null);
  const [rolloutState, setRolloutState] = useState(null);
  const [rebalancePlan, setRebalancePlan] = useState(null);
  const [events, setEvents] = useState([]);
  const [interactionStatus, setInteractionStatus] = useState(null);
  const [knowledgeVaultStatus, setKnowledgeVaultStatus] = useState(null);
  const [knowledgeVaultGraph, setKnowledgeVaultGraph] = useState({
    nodes: [],
    edges: [],
    warnings: [],
  });
  const [knowledgeVaultGraphBusy, setKnowledgeVaultGraphBusy] = useState(false);
  const [knowledgeVaultGraphError, setKnowledgeVaultGraphError] = useState("");
  const [planeKnowledge, setPlaneKnowledge] = useState({
    results: [],
    graph: { nodes: [], edges: [], warnings: [] },
    busy: false,
    error: "",
  });
  const [modelLibrary, setModelLibrary] = useState({ items: [], roots: [], jobs: [], nodes: [] });
  const [skillsFactory, setSkillsFactory] = useState({
    items: [],
    groups: [],
    busy: false,
    error: "",
    search: "",
    sort: "name",
    selectedGroupPath: "",
    expandedGroupPaths: [""],
  });
  const [selectedTab, setSelectedTab] = useState("status");
  const [chatMessages, setChatMessages] = useState([]);
  const [chatInput, setChatInput] = useState("");
  const [chatLanguage, setChatLanguage] = useState("en");
  const [chatBusy, setChatBusy] = useState(false);
  const [chatError, setChatError] = useState("");
  const [metricHistory, setMetricHistory] = useState({});
  const [telemetryChart, setTelemetryChart] = useState({
    open: false,
    title: "",
    meta: "",
    historyKey: "",
    data: [],
    valueFormatter: null,
  });
  const [interactionPaneWidth, setInteractionPaneWidth] = useState(34);
  const [draggingDivider, setDraggingDivider] = useState(false);
  const [loading, setLoading] = useState(true);
  const [actionBusy, setActionBusy] = useState("");
  const [modelLibraryBusy, setModelLibraryBusy] = useState("");
  // The paths of the saved training models that a checked deletion removes now.
  const [trainedModelDeletions, setTrainedModelDeletions] = useState([]);
  const [huggingFaceAuth, setHuggingFaceAuth] = useState({
    connected: false,
    username: "",
  });
  const [huggingFaceToken, setHuggingFaceToken] = useState("");
  const [huggingFaceBusy, setHuggingFaceBusy] = useState(false);
  const [huggingFaceError, setHuggingFaceError] = useState("");
  const modelsTab = MODELS_TABS.includes(routeSearch.get("tab")) ? routeSearch.get("tab") : "library";
  function setModelsTab(tab) {
    navigate({ pathname: pagePath("models"), search: tab === "library" ? "" : `?tab=${tab}` }, { replace: true });
  }
  const [visibleModelCount, setVisibleModelCount] = useState(MODEL_LIBRARY_PAGE_SIZE);
  const [modelJobPage, setModelJobPage] = useState(0);
  const [trainingJobs, setTrainingJobs] = useState([]);
  const [trainingView, setTrainingView] = useState("history");
  const trainingJobsPending = useRef(null);
  const [modelDownloadForm, setModelDownloadForm] = useState({
    modelId: "",
    targetRoot: "",
    targetNodeName: "",
    targetSubdir: "",
    sourceRepo: "",
    sourceRevision: "main",
    sourceUrls: "",
    format: "unknown",
    formatLocked: false,
    targetSelectionTouched: false,
    transport: "xet",
  });
  const [quantizationSearch, setQuantizationSearch] = useState("");
  const [quantizationFilter, setQuantizationFilter] = useState("all");
  const [quantizationDialog, setQuantizationDialog] = useState({
    open: false,
    item: null,
    quantization: MODEL_LIBRARY_GGUF_QUANTIZATIONS[0],
  });
  const [apiError, setApiError] = useState("");
  // The error of a user action on a plane: { planeName, text }. A refresh does not remove it.
  const [actionError, setActionError] = useState(null);
  const [apiHealthy, setApiHealthy] = useState(false);
  const [streamHealthy, setStreamHealthy] = useState(false);
  const [lastRefreshAt, setLastRefreshAt] = useState("");
  const [lastEventName, setLastEventName] = useState("none");
  const [pendingOperation, setPendingOperation] = useState(null);
  const [planeDialog, setPlaneDialog] = useState(EMPTY_PLANE_DIALOG);
  const [skillsDialog, setSkillsDialog] = useState({
    open: false,
    planeName: "",
    items: [],
    mode: "",
    form: buildEmptySkillBindingForm(),
    busy: false,
    error: "",
  });
  const refreshTimerRef = useRef(null);
  // The ids of the model deletions whose result this page has not shown.
  const openModelDeletions = useRef(new Set());
  const refreshSequenceRef = useRef(0);
  const liveRefreshSequenceRef = useRef(0);
  const fullRefreshInFlightRef = useRef(false);
  const selectedPlaneRef = useRef(selectedPlane);
  const eventSourceRef = useRef(null);
  const telemetrySourceRef = useRef(null);
  const globalHostObservationsRef = useRef(null);
  const globalTelemetryStoreRef = useRef(createTelemetryStore());
  const planeTelemetryStoreRef = useRef(createTelemetryStore());
  const chatAbortRef = useRef(null);
  const interactionSplitRef = useRef(null);
  const chatTranscriptRef = useRef(null);
  const chatTranscriptEndRef = useRef(null);
  const modelLibraryListRef = useRef(null);
  const modelLibraryLoadMoreRef = useRef(null);
  useEffect(() => {
    selectedPlaneRef.current = selectedPlane;
    planeTelemetryStoreRef.current = createTelemetryStore();
  }, [selectedPlane]);
  function resetProtectedData() {
    setPlanes([]);
    setPlaneDetail(null);
    setDashboard(null);
    setHostObservations(null);
    setGlobalHostObservations(null);
    globalHostObservationsRef.current = null;
    globalTelemetryStoreRef.current = createTelemetryStore();
    planeTelemetryStoreRef.current = createTelemetryStore();
    setHostdHosts([]);
    setDiskState(null);
    setRolloutState(null);
    setRebalancePlan(null);
    setEvents([]);
    setInteractionStatus(null);
    setKnowledgeVaultStatus(null);
    setKnowledgeVaultGraph({ nodes: [], edges: [], warnings: [] });
    setKnowledgeVaultGraphBusy(false);
    setKnowledgeVaultGraphError("");
    setPlaneKnowledge({
      results: [],
      graph: { nodes: [], edges: [], warnings: [] },
      busy: false,
      error: "",
    });
    setModelLibrary({ items: [], roots: [], jobs: [], nodes: [] });
    setHuggingFaceAuth({ connected: false, username: "" });
    setHuggingFaceToken("");
    setHuggingFaceError("");
    setTrainingJobs([]);
    setSkillsFactory({
      items: [],
      groups: [],
      busy: false,
      error: "",
      search: "",
      sort: "name",
      selectedGroupPath: "",
      expandedGroupPaths: [""],
    });
    setUserStorage({ items: [], authLog: [], search: "" });
    setChatMessages([]);
    setChatError("");
    setApiHealthy(false);
    setStreamHealthy(false);
    setQuantizationSearch("");
    setQuantizationFilter("all");
    setQuantizationDialog({
      open: false,
      item: null,
      quantization: MODEL_LIBRARY_GGUF_QUANTIZATIONS[0],
    });
    setSkillsDialog({
      open: false,
      planeName: "",
      items: [],
      mode: "",
      form: buildEmptySkillBindingForm(),
      busy: false,
      error: "",
    });
  }
  function handleUnauthorized() {
    resetProtectedData();
    setAuthState((current) => ({
      ...current,
      loading: false,
      authenticated: false,
      user: null,
      loginLink: null,
    }));
    setSshKeys([]);
    setAuthError("");
  }
  // Any request that gets 401 while the user is signed in ends the session
  // at once: the protected data goes, and the app shows the sign-in page.
  // The URL stays, so the user comes back to the same page after sign-in.
  // A 401 during sign-in is a failed sign-in, and its error message stays.
  const signedInRef = useRef(false);
  signedInRef.current = authState.authenticated;
  const handleUnauthorizedRef = useRef(handleUnauthorized);
  handleUnauthorizedRef.current = handleUnauthorized;
  useEffect(
    () =>
      onUnauthorized(() => {
        if (signedInRef.current) {
          signedInRef.current = false;
          handleUnauthorizedRef.current();
        }
      }),
    [],
  );
  async function refreshAuthState() {
    const payload = await fetchJson("/api/v1/auth/state");
    const nextState = {
      loading: false,
      authenticated: payload.authenticated === true,
      setupRequired: payload.setup_required === true,
      user: payload.user || null,
      // Set when a login link opened the session: { link_id, owner, expires_at }.
      loginLink: payload.login_link || null,
    };
    setAuthState(nextState);
    setAuthMode(
      nextState.setupRequired
        ? "bootstrap"
        : authForm.inviteToken
          ? "register"
          : nextState.authenticated
            ? authMode
            : "login",
    );
    return nextState;
  }
  async function refreshAccessData() {
    if (!authState.authenticated) {
      return;
    }
    try {
      const sshKeysPayload = await fetchJson("/api/v1/auth/ssh-keys");
      setSshKeys(Array.isArray(sshKeysPayload.items) ? sshKeysPayload.items : []);
      if (authState.user?.role === "admin") {
        const [userStoragePayload, userStorageLogPayload] = await Promise.all([
          fetchJson(userStoragePath()),
          fetchJson(userStoragePath("auth-log?limit=25")),
        ]);
        setUserStorage((current) => ({
          ...current,
          items: Array.isArray(userStoragePayload.items) ? userStoragePayload.items : [],
          authLog: Array.isArray(userStorageLogPayload.items) ? userStorageLogPayload.items : [],
        }));
      } else {
        setUserStorage((current) => ({ ...current, items: [], authLog: [] }));
      }
      setAccessError("");
    } catch (error) {
      if (error?.status === 401) {
        handleUnauthorized();
        return;
      }
      setAccessError(error.message || String(error));
    }
  }
  async function loadPlanes(preferredPlane = selectedPlane) {
    const payload = await fetchJson("/api/v1/planes");
    const items = Array.isArray(payload.items) ? payload.items : [];
    setPlanes(items);
    setPlanesLoaded(true);
    const planeExists =
      preferredPlane && items.some((item) => item.name === preferredPlane);
    const nextPlane = planeExists ? preferredPlane : "";
    if (nextPlane !== selectedPlane) {
      selectedPlaneRef.current = nextPlane;
      startTransition(() => {
        setSelectedPlane(nextPlane);
      });
    }
    return nextPlane;
  }
  async function refreshModelLibrary() {
    try {
      const payload = await fetchJson(modelLibraryPath());
      const nextJobs = Array.isArray(payload.jobs) ? payload.jobs : [];
      startTransition(() => {
        setModelLibrary({
          items: Array.isArray(payload.items) ? payload.items : [],
          roots: Array.isArray(payload.roots) ? payload.roots : [],
          jobs: nextJobs,
          nodes: Array.isArray(payload.nodes) ? payload.nodes : [],
        });
      });
      setModelJobPage((current) => {
        const nextPageCount = Math.max(
          1,
          Math.ceil(nextJobs.length / MODEL_LIBRARY_JOB_PAGE_SIZE),
        );
        return Math.min(current, nextPageCount - 1);
      });
      return payload;
    } catch (error) {
      if (error?.status === 401) {
        handleUnauthorized();
        return undefined;
      }
      throw error;
    }
  }
  async function refreshHuggingFaceAuth() {
    try {
      const payload = await fetchJson(modelLibraryPath("huggingface-auth"));
      setHuggingFaceAuth({
        connected: payload.connected === true,
        username: payload.username || "",
      });
      setHuggingFaceError("");
    } catch (error) {
      if (error?.status === 401) {
        handleUnauthorized();
        return;
      }
      setHuggingFaceError(error.message || String(error));
    }
  }
  async function saveHuggingFaceAuth(event) {
    event.preventDefault();
    if (!huggingFaceToken.trim()) {
      setHuggingFaceError("Enter a Hugging Face access token.");
      return;
    }
    setHuggingFaceBusy(true);
    setHuggingFaceError("");
    try {
      const payload = await fetchJson(modelLibraryPath("huggingface-auth"), {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ token: huggingFaceToken.trim() }),
      });
      setHuggingFaceAuth({ connected: true, username: payload.username || "" });
    } catch (error) {
      if (error?.status === 401 && error?.payload?.status !== "authentication_failed") {
        handleUnauthorized();
        return;
      }
      setHuggingFaceError(error.message || String(error));
    } finally {
      setHuggingFaceToken("");
      setHuggingFaceBusy(false);
    }
  }
  async function refreshModelLibraryJobs() {
    try {
      const payload = await fetchJson(modelLibraryJobsPath());
      const nextJobs = Array.isArray(payload.jobs) ? payload.jobs : [];
      startTransition(() => {
        setModelLibrary((current) => ({
          ...current,
          jobs: nextJobs,
        }));
      });
      setModelJobPage((current) => {
        const nextPageCount = Math.max(
          1,
          Math.ceil(nextJobs.length / MODEL_LIBRARY_JOB_PAGE_SIZE),
        );
        return Math.min(current, nextPageCount - 1);
      });
    } catch (error) {
      if (error?.status === 401) {
        handleUnauthorized();
        return;
      }
      throw error;
    }
  }
  async function refreshTrainingJobs() {
    if (trainingJobsPending.current) return trainingJobsPending.current;
    const pending = (async () => {
      try {
        const payload = await fetchJson(`${trainingPath()}?view=summary`);
        startTransition(() => {
          setTrainingJobs(Array.isArray(payload.jobs) ? payload.jobs : []);
        });
      } catch (error) {
        if (error?.status === 401) {
          handleUnauthorized();
          return;
        }
        throw error;
      }
    })();
    trainingJobsPending.current = pending;
    try { return await pending; }
    finally { if (trainingJobsPending.current === pending) trainingJobsPending.current = null; }
  }
  const knowledgeGraphReadRef = useRef(null);
  async function refreshKnowledgeVaultGraph() {
    if (knowledgeGraphReadRef.current) return;
    const controller = new AbortController();
    knowledgeGraphReadRef.current = controller;
    setKnowledgeVaultGraphBusy(true);
    setKnowledgeVaultGraphError("");
    try {
      const graphPayload = await fetchJson(knowledgeVaultPath("graph-overview"), {
        signal: controller.signal,
        method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify({}),
      });
      if (!controller.signal.aborted) setKnowledgeVaultGraph(current => areKnowledgeGraphsEqual(current, graphPayload) ? current : graphPayload);
    } catch (error) {
      if (error.name === "AbortError") return;
      if (error?.status === 401) {
        handleUnauthorized();
        return;
      }
      setKnowledgeVaultGraphError(error.message || String(error));
      const emptyGraph = { nodes: [], edges: [], warnings: [] };
      setKnowledgeVaultGraph((current) =>
        areKnowledgeGraphsEqual(current, emptyGraph) ? current : emptyGraph,
      );
    } finally {
      if (knowledgeGraphReadRef.current === controller) {
        knowledgeGraphReadRef.current = null;
        setKnowledgeVaultGraphBusy(false);
      }
    }
  }
  async function refreshPlaneKnowledge() {
    if (!selectedPlane) {
      return;
    }
    setPlaneKnowledge((current) => ({ ...current, busy: true, error: "" }));
    try {
      const selectedKnowledgeIds = selectedKnowledgeIdsFromDesiredState(desiredStateV2 || desiredState);
      const selected = selectedKnowledgeIds.length > 0;
      const graph = await fetchJson(planeKnowledgeVaultPath(selectedPlane, selected ? "graph-neighborhood" : "graph-overview"), {
        method: "POST", headers: { "Content-Type": "application/json" },
        body: JSON.stringify(selected ? { knowledge_ids: selectedKnowledgeIds, depth: 1 } : {}),
      });
      const results = normalizeKnowledgeResults(graph.nodes);
      setPlaneKnowledge((current) => ({
        ...current,
        results,
        graph,
        busy: false,
        error: "",
      }));
    } catch (error) {
      if (error?.status === 401) {
        handleUnauthorized();
        return;
      }
      setPlaneKnowledge((current) => ({
        ...current,
        results: [],
        graph: { nodes: [], edges: [], warnings: [] },
        busy: false,
        error: error.message || String(error),
      }));
    }
  }
  async function refreshSkillsFactory() {
    try {
      const payload = await fetchJson(skillsFactoryPath());
      const nextItems = Array.isArray(payload.skills) ? payload.skills : [];
      const nextGroups = Array.isArray(payload.groups) ? payload.groups : [];
      const nextTree = buildSkillsFactoryGroupTree(nextItems, nextGroups);
      const nextPaths = new Set(collectSkillsFactoryTreePaths(nextTree));
      setSkillsFactory((current) => ({
        ...current,
        items: nextItems,
        groups: nextGroups,
        selectedGroupPath: nextPaths.has(current.selectedGroupPath)
          ? current.selectedGroupPath
          : "",
        expandedGroupPaths: Array.isArray(current.expandedGroupPaths)
          ? current.expandedGroupPaths.filter((path) => nextPaths.has(path))
          : [""],
        error: "",
      }));
    } catch (error) {
      if (error?.status === 401) {
        handleUnauthorized();
        return;
      }
      setSkillsFactory((current) => ({
        ...current,
        error: error.message || String(error),
      }));
    }
  }
  async function refreshAll(planeOverride) {
    fullRefreshInFlightRef.current = true;
    const refreshId = ++refreshSequenceRef.current;
    const requestedPlane = planeOverride ?? selectedPlaneRef.current;
    const shouldCommitFleet = () =>
      refreshId === refreshSequenceRef.current && selectedPlaneRef.current === "";
    const shouldCommitPlane = (planeName) =>
      refreshId === refreshSequenceRef.current && selectedPlaneRef.current === planeName;
    const shouldCommitError = () => refreshId === refreshSequenceRef.current;
    if (!dashboard && !planeDetail && planes.length === 0) {
      setLoading(true);
    }
    setApiError("");
    try {
      const planeName = await loadPlanes(requestedPlane);
      const globalHostObservationsRequest = fetchJson(
        queryPath("/api/v1/host-observations", {
          stale_after: 30,
        }),
      );
      const hostdHostsRequest = fetchJson(hostdHostsPath());
      const knowledgeVaultStatusRequest = fetchJson(knowledgeVaultPath());
      if (!planeName) {
        const [
          dashboardPayload,
          globalHostObservationsPayload,
          hostdHostsPayload,
          knowledgeVaultStatusPayload,
        ] = await Promise.all([
          fetchJson(queryPath("/api/v1/dashboard", { stale_after: 30 })),
          globalHostObservationsRequest,
          hostdHostsRequest,
          knowledgeVaultStatusRequest,
        ]);
        if (!shouldCommitFleet()) {
          return;
        }
        const globalObservationItems = hostObservationItemsFromPayload(
          globalHostObservationsPayload,
        );
        const serverSummary = summarizeGlobalObservations(globalObservationItems);
        setPlaneDetail(null);
        setDashboard(dashboardPayload);
        setHostObservations(null);
        setGlobalHostObservations(globalHostObservationsPayload);
        setHostdHosts(Array.isArray(hostdHostsPayload.items) ? hostdHostsPayload.items : []);
        setKnowledgeVaultStatus(knowledgeVaultStatusPayload);
        setMetricHistory((current) =>
          appendMetricHistory(
            current,
            buildServerMetricSamples(
              serverSummary,
              globalObservationItems.length,
            ),
            Date.now(),
          ),
        );
        setDiskState(null);
        setRolloutState(null);
        setRebalancePlan(null);
        setEvents([]);
        setInteractionStatus(null);
        setApiHealthy(true);
        setLastRefreshAt(new Date().toISOString());
        return;
      }

      const [
        planePayload,
        dashboardPayload,
        hostObservationsPayload,
        globalHostObservationsPayload,
        diskPayload,
        rolloutPayload,
        rebalancePayload,
        eventsPayload,
        interactionPayload,
        hostdHostsPayload,
        knowledgeVaultStatusPayload,
      ] = await Promise.all([
        fetchJson(planePath(planeName)),
        fetchJson(planePath(planeName, "dashboard")),
        fetchJson(
          queryPath("/api/v1/host-observations", {
            plane: planeName,
            stale_after: 30,
          }),
        ),
        globalHostObservationsRequest,
        fetchJson(queryPath("/api/v1/disk-state", { plane: planeName })),
        fetchJson(queryPath("/api/v1/rollout-actions", { plane: planeName })),
        fetchJson(
          queryPath("/api/v1/rebalance-plan", {
            plane: planeName,
            stale_after: 30,
          }),
        ),
        fetchJson(
          queryPath("/api/v1/events", {
            plane: planeName,
            limit: EVENT_LIMIT,
          }),
        ),
        fetchJson(interactionPath(planeName, "status")),
        hostdHostsRequest,
        knowledgeVaultStatusRequest,
      ]);
      if (!shouldCommitPlane(planeName)) {
        return;
      }

      setPlaneDetail(planePayload);
      setDashboard(dashboardPayload);
      setHostObservations(hostObservationsPayload);
      setGlobalHostObservations(globalHostObservationsPayload);
      setHostdHosts(Array.isArray(hostdHostsPayload.items) ? hostdHostsPayload.items : []);
      setDiskState(diskPayload);
      setRolloutState(rolloutPayload);
      setRebalancePlan(rebalancePayload);
      setEvents(Array.isArray(eventsPayload.events) ? eventsPayload.events : []);
      setInteractionStatus(interactionPayload);
      setKnowledgeVaultStatus(knowledgeVaultStatusPayload);
      const globalObservationItems = hostObservationItemsFromPayload(
        globalHostObservationsPayload,
      );
      const serverSummary = summarizeGlobalObservations(globalObservationItems);
      const dashboardRuntime = dashboardPayload?.runtime || {};
      const observationItems = hostObservationItemsFromPayload(hostObservationsPayload);
      const observedInstancesCount = observationItems.reduce((count, observation) => {
        const instances = observedInstancesForObservation(observation);
        return count + instances.length;
      }, 0);
      const readyNodeCount =
        Number(dashboardRuntime.ready_nodes ?? 0) > 0 || observationItems.length === 0
          ? Number(dashboardRuntime.ready_nodes ?? 0)
          : observationItems.filter((item) => {
              const status = String(item?.status || "").toLowerCase();
              return status !== "stale" && status !== "failed" && status !== "error";
            }).length;
      const missingRuntimeCount = observationItems.filter(
        (observation) =>
          observation?.runtime_status?.available !== true &&
          observation?.instance_runtimes?.available !== true,
      ).length;
      setMetricHistory((current) =>
        appendMetricHistory(
          current,
          {
            ...buildServerMetricSamples(
              serverSummary,
              globalObservationItems.length,
            ),
            ...buildPlaneMetricSamples({
              planeName,
              readyNodes: readyNodeCount,
              observedInstanceCount:
                observedInstancesCount > 0
                  ? observedInstancesCount
                  : Number(dashboardPayload?.plane?.instance_count ?? 0),
              rolloutActions: Number(dashboardPayload?.rollout?.total_actions ?? 0),
              alertCount: Number((dashboardPayload?.alerts || {}).total ?? 0),
              missingRuntimeNodes: missingRuntimeCount,
            }),
          },
          Date.now(),
        ),
      );
      setApiHealthy(true);
      setLastRefreshAt(new Date().toISOString());
    } catch (error) {
      if (error?.status === 401) {
        handleUnauthorized();
        return;
      }
      if (!shouldCommitError()) {
        return;
      }
      if (error?.status === 404 && requestedPlane && selectedPlaneRef.current === requestedPlane) {
        selectedPlaneRef.current = "";
        startTransition(() => {
          setSelectedPlane("");
          setPlaneDetail(null);
          setHostObservations(null);
        });
        setApiError("");
        setApiHealthy(true);
        return;
      }
      setApiHealthy(false);
      setApiError(error.message || String(error));
    } finally {
      if (shouldCommitError()) {
        setLoading(false);
      }
      if (refreshId === refreshSequenceRef.current) {
        fullRefreshInFlightRef.current = false;
      }
    }
  }
  async function refreshSelectedPlaneLive(planeName = selectedPlaneRef.current) {
    if (!planeName) {
      return;
    }
    const refreshId = ++liveRefreshSequenceRef.current;
    const shouldCommit = () =>
      refreshId === liveRefreshSequenceRef.current && selectedPlaneRef.current === planeName;
    setApiError("");
    try {
      const [
        dashboardPayload,
        interactionPayload,
      ] = await Promise.all([
        fetchJson(planePath(planeName, "dashboard")),
        fetchJson(interactionPath(planeName, "status")),
      ]);
      if (!shouldCommit()) {
        return;
      }
      setDashboard(dashboardPayload);
      setInteractionStatus(interactionPayload);

      const globalObservationItems = hostObservationItemsFromPayload(globalHostObservations);
      const serverSummary = summarizeGlobalObservations(globalObservationItems);
      const dashboardRuntime = dashboardPayload?.runtime || {};
      const observationItems = hostObservationItemsFromPayload(hostObservations);
      const observedInstancesCount = observationItems.reduce((count, observation) => {
        const instances = observedInstancesForObservation(observation);
        return count + instances.length;
      }, 0);
      const readyNodeCount =
        Number(dashboardRuntime.ready_nodes ?? 0) > 0 || observationItems.length === 0
          ? Number(dashboardRuntime.ready_nodes ?? 0)
          : observationItems.filter((item) => {
              const status = String(item?.status || "").toLowerCase();
              return status !== "stale" && status !== "failed" && status !== "error";
            }).length;
      const missingRuntimeCount = observationItems.filter(
        (observation) =>
          observation?.runtime_status?.available !== true &&
          observation?.instance_runtimes?.available !== true,
      ).length;
      setMetricHistory((current) =>
        appendMetricHistory(
          current,
          {
            ...buildServerMetricSamples(
              serverSummary,
              globalObservationItems.length,
            ),
            ...buildPlaneMetricSamples({
              planeName,
              readyNodes: readyNodeCount,
              observedInstanceCount:
                observedInstancesCount > 0
                  ? observedInstancesCount
                  : Number(dashboardPayload?.plane?.instance_count ?? 0),
              rolloutActions: Number(dashboardPayload?.rollout?.total_actions ?? 0),
              alertCount: Number((dashboardPayload?.alerts || {}).total ?? 0),
              missingRuntimeNodes: missingRuntimeCount,
            }),
          },
          Date.now(),
        ),
      );
      setApiHealthy(true);
      setLastRefreshAt(new Date().toISOString());
    } catch (error) {
      if (error?.status === 401) {
        handleUnauthorized();
        return;
      }
      if (!shouldCommit()) {
        return;
      }
      setApiHealthy(false);
      setApiError(error.message || String(error));
    }
  }
  function openTelemetryChart(title, history, meta, valueFormatter = null, historyKey = "") {
    setTelemetryChart({
      open: true,
      title,
      meta,
      historyKey,
      data: Array.isArray(history) ? history : [],
      valueFormatter,
    });
  }
  async function completeAuthentication(method, beginPayload) {
    setAuthBusy(true);
    setAuthError("");
    try {
      const begin = await fetchJson(`/api/v1/auth/${method}/begin`, {
        method: "POST",
        headers: {
          "Content-Type": "application/json",
        },
        body: JSON.stringify(beginPayload),
      });
      const response =
        method === "login"
          ? await startAuthentication({ optionsJSON: begin.options })
          : await startRegistration({ optionsJSON: begin.options });
      await fetchJson(`/api/v1/auth/${method}/finish`, {
        method: "POST",
        headers: {
          "Content-Type": "application/json",
        },
        body: JSON.stringify({
          flow_id: begin.flow_id,
          response,
        }),
      });
      if (method === "register" && stripPublicBasePath(window.location.pathname).startsWith("/register/")) {
        window.history.replaceState({}, "", publicPath("/"));
      }
      const nextAuth = await refreshAuthState();
      if (nextAuth.authenticated) {
        await Promise.all([
          refreshAccessData(),
          refreshAll(selectedPlane),
          refreshModelLibrary(),
          refreshSkillsFactory(),
        ]);
      }
    } catch (error) {
      setAuthError(error.message || String(error));
    } finally {
      setAuthBusy(false);
    }
  }
  async function handleBootstrapSubmit(event) {
    event.preventDefault();
    await completeAuthentication("bootstrap", {
      username: authForm.username.trim(),
    });
  }
  async function handleLoginSubmit(event) {
    event.preventDefault();
    await completeAuthentication("login", {
      username: authForm.username.trim(),
    });
  }
  async function handleRegisterSubmit(event) {
    event.preventDefault();
    // A recovery invite adds a passkey to the user of the invite; the controller
    // ignores a username for it.
    await completeAuthentication("register", {
      invite_token: authForm.inviteToken.trim(),
      ...(inviteLookup?.kind === "recovery" ? {} : { username: authForm.username.trim() }),
    });
  }
  async function handleLogout() {
    setAccessBusy("logout");
    try {
      await fetchJson("/api/v1/auth/logout", { method: "POST" });
    } catch (_) {
      // The server clears the cookie even when the session is already gone.
    } finally {
      setAccessBusy("");
      handleUnauthorized();
    }
  }
  async function handleAddSshKey(event) {
    event.preventDefault();
    setAccessBusy("create-ssh-key");
    setAccessError("");
    try {
      await fetchJson("/api/v1/auth/ssh-keys", {
        method: "POST",
        headers: {
          "Content-Type": "application/json",
        },
        body: JSON.stringify({
          label: sshKeyForm.label.trim(),
          public_key: sshKeyForm.publicKey.trim(),
        }),
      });
      setSshKeyForm({ label: "", publicKey: "" });
      await refreshAccessData();
    } catch (error) {
      if (error?.status === 401) {
        handleUnauthorized();
        return;
      }
      setAccessError(error.message || String(error));
    } finally {
      setAccessBusy("");
    }
  }
  async function handleDeleteSshKey(keyId) {
    setAccessBusy(`delete-ssh-key:${keyId}`);
    try {
      await fetchJson(`/api/v1/auth/ssh-keys/${keyId}`, { method: "DELETE" });
      await refreshAccessData();
    } catch (error) {
      if (error?.status === 401) {
        handleUnauthorized();
        return;
      }
      setAccessError(error.message || String(error));
    } finally {
      setAccessBusy("");
    }
  }
  async function handleAddUserStorageUser(event) {
    event.preventDefault();
    setAccessBusy("create-user-storage-user");
    setAccessError("");
    try {
      await fetchJson(userStoragePath(), {
        method: "POST",
        headers: {
          "Content-Type": "application/json",
        },
        body: JSON.stringify({
          name: userStorageForm.name.trim(),
          public_key: userStorageForm.publicKey.trim(),
        }),
      });
      setUserStorageForm({ name: "", publicKey: "" });
      await refreshAccessData();
    } catch (error) {
      if (error?.status === 401) {
        handleUnauthorized();
        return;
      }
      setAccessError(error.message || String(error));
    } finally {
      setAccessBusy("");
    }
  }
  async function handleDeleteUserStorageUser(userId) {
    setAccessBusy(`delete-user-storage-user:${userId}`);
    try {
      await fetchJson(userStoragePath(userId), { method: "DELETE" });
      await refreshAccessData();
    } catch (error) {
      if (error?.status === 401) {
        handleUnauthorized();
        return;
      }
      setAccessError(error.message || String(error));
    } finally {
      setAccessBusy("");
    }
  }
  // A saved training model has a checked deletion without a job. The Controller
  // completes it when a client reads its status.
  async function followTrainedModelDeletion(entry, { plan_id, run_id }) {
    setTrainedModelDeletions((paths) => [...paths, entry.path]);
    try {
      let state = "queued";
      let failedReads = 0;
      while (["issuing", "queued"].includes(state)) {
        await delay(3000);
        try {
          ({ state } = await fetchJson(modelLibraryPath("deletion-status"), {
            method: "POST",
            body: JSON.stringify({ plan_id, run_id }),
          }));
          failedReads = 0;
        } catch (error) {
          if (error.status === 401) {
            return;
          }
          // No answer and a server error can be a restart of the Controller.
          failedReads += 1;
          if ((error.status >= 400 && error.status < 500) || failedReads === 10) {
            throw error;
          }
        }
      }
      if (state !== "completed") {
        showError(`The deletion of ${entry.name || entry.path} did not complete: ${state}. Delete it again to continue.`);
      }
      await refreshModelLibrary();
    } finally {
      setTrainedModelDeletions((paths) => paths.filter((path) => path !== entry.path));
    }
  }
  async function deleteModelLibraryEntry(entry) {
    return act(async () => {
      if (!entry?.path) {
        return;
      }
      const confirmed = await confirm(
        `Delete model artifact ${entry.name || entry.path}? This removes the underlying data from disk.`,
      );
      if (!confirmed) {
        return;
      }
      setModelLibraryBusy(`delete:${entry.path}`);
      try {
        const result = await fetchJson(modelLibraryPath(), {
          method: "DELETE",
          headers: {
            "Content-Type": "application/json",
          },
          body: JSON.stringify({ path: entry.path }),
        });
        if (result.job) {
          openModelDeletions.current.add(result.job.id);
        } else {
          followTrainedModelDeletion(entry, result).catch(showError);
        }
        showSuccess(result.message);
        await refreshModelLibrary();
        await refreshAll(selectedPlane);
      } finally {
        setModelLibraryBusy("");
      }
    });
  }
  async function enqueueModelLibraryDownload() {
    return act(async () => {
      const sourceUrls = normalizeModelDownloadSourceUrls(modelDownloadForm.sourceUrls);
      const sourceRepo = modelDownloadForm.sourceRepo.trim();
      if (
        (!modelDownloadForm.targetRoot.trim() && !modelDownloadForm.targetNodeName.trim()) ||
        (sourceUrls.length === 0 && !sourceRepo)
      ) {
        return;
      }
      setModelLibraryBusy("download");
      try {
        await fetchJson(modelLibraryPath("download"), {
          method: "POST",
          headers: {
            "Content-Type": "application/json",
          },
          body: JSON.stringify({
            model_id: modelDownloadForm.modelId.trim() || undefined,
            target_root: modelDownloadForm.targetRoot.trim() || undefined,
            target_node_name: modelDownloadForm.targetNodeName.trim() || undefined,
            target_subdir: modelDownloadForm.targetSubdir.trim() || undefined,
            source_type: sourceRepo ? "huggingface_repo" : undefined,
            source_repo: sourceRepo || undefined,
            source_revision: sourceRepo ? modelDownloadForm.sourceRevision.trim() || "main" : undefined,
            source_urls: sourceRepo ? undefined : sourceUrls,
            format: modelDownloadForm.format,
            transport: modelDownloadForm.transport,
          }),
        });
        setModelDownloadForm((current) => ({
          ...current,
          sourceRepo: "",
          sourceUrls: "",
          format: "unknown",
          formatLocked: false,
        }));
        await refreshModelLibrary();
        await refreshAll(selectedPlane);
        return true;
      } finally {
        setModelLibraryBusy("");
      }
    });
  }
  async function setHostStorageRole(host, enabled) {
    return act(async () => {
      const nodeName = host?.node_name;
      if (!nodeName) {
        return;
      }
      setActionBusy(`storage-role:${nodeName}`);
      try {
        await fetchJson(`/api/v1/hostd/hosts/${encodeURIComponent(nodeName)}/storage-role`, {
          method: "POST",
          headers: {
            "Content-Type": "application/json",
          },
          body: JSON.stringify({
            enabled,
            message: enabled
              ? "storage role enabled from web ui"
              : "storage role disabled from web ui",
          }),
        });
        await Promise.all([refreshAll(selectedPlane), refreshModelLibrary()]);
      } finally {
        setActionBusy("");
      }
    });
  }
  async function setHostKnowledgeVault(host, enabled) {
    return act(async () => {
      const nodeName = host?.node_name;
      if (!nodeName) {
        return;
      }
      const confirmation = enabled
        ? `Start Knowledge Vault on ${nodeName}?`
        : `Stop Knowledge Vault on ${nodeName}?`;
      if (!await confirm(confirmation)) {
        return;
      }
      setActionBusy(`knowledge-vault:${nodeName}`);
      try {
        await fetchJson(knowledgeVaultPath(enabled ? "apply" : "stop"), {
          method: "POST",
          headers: {
            "Content-Type": "application/json",
          },
          body: JSON.stringify({
            service_id: "kv_default",
            node_name: nodeName,
          }),
        });
        const [statusPayload] = await Promise.all([
          fetchJson(knowledgeVaultPath()),
          refreshAll(selectedPlane),
        ]);
        setKnowledgeVaultStatus(statusPayload);
      } finally {
        setActionBusy("");
      }
    });
  }
  async function stopModelLibraryJob(job) {
    return act(async () => {
      if (!job?.id) {
        return;
      }
      setModelLibraryBusy(`stop:${job.id}`);
      try {
        await fetchJson(modelLibraryPath("jobs/stop"), {
          method: "POST",
          headers: {
            "Content-Type": "application/json",
          },
          body: JSON.stringify({ job_id: job.id }),
        });
        await refreshModelLibrary();
      } finally {
        setModelLibraryBusy("");
      }
    });
  }
  async function resumeModelLibraryJob(job) {
    return act(async () => {
      if (!job?.id) {
        return;
      }
      setModelLibraryBusy(`resume:${job.id}`);
      try {
        await fetchJson(modelLibraryPath("jobs/resume"), {
          method: "POST",
          headers: {
            "Content-Type": "application/json",
          },
          body: JSON.stringify({ job_id: job.id }),
        });
        await refreshModelLibrary();
      } finally {
        setModelLibraryBusy("");
      }
    });
  }
  async function hideModelLibraryJob(job) {
    return act(async () => {
      if (!job?.id) {
        return;
      }
      setModelLibraryBusy(`hide:${job.id}`);
      try {
        await fetchJson(modelLibraryPath("jobs/hide"), {
          method: "POST",
          headers: {
            "Content-Type": "application/json",
          },
          body: JSON.stringify({ job_id: job.id }),
        });
        await refreshModelLibrary();
      } finally {
        setModelLibraryBusy("");
      }
    });
  }
  function openQuantizationDialog(item) {
    const options = modelLibraryQuantizationOptionsForItem(item);
    setQuantizationDialog({
      open: true,
      item,
      quantization: options[0] || MODEL_LIBRARY_GGUF_QUANTIZATIONS[0],
    });
  }
  function closeQuantizationDialog() {
    setQuantizationDialog({
      open: false,
      item: null,
      quantization: MODEL_LIBRARY_GGUF_QUANTIZATIONS[0],
    });
  }
  async function enqueueModelQuantization() {
    return act(async () => {
      if (!quantizationDialog.item?.path) {
        return;
      }
      setModelLibraryBusy(`quantize:${quantizationDialog.item.path}`);
      try {
        await fetchJson(modelLibraryPath("quantize"), {
          method: "POST",
          headers: {
            "Content-Type": "application/json",
          },
          body: JSON.stringify({
            source_path: quantizationDialog.item.path,
            quantization: quantizationDialog.quantization,
            replace_existing: true,
          }),
        });
        closeQuantizationDialog();
        await refreshModelLibrary();
      } finally {
        setModelLibraryBusy("");
      }
    });
  }
  async function deleteModelLibraryJob(job) {
    return act(async () => {
      if (!job?.id) {
        return;
      }
      const confirmed = await confirm(
        normalizeModelLibraryJobKind(job.job_kind) === "deletion"
          ? `Remove the record of the deletion of ${job.model_id}? This does not change model files.`
          : `Delete download job ${job.model_id || job.id}? This removes the job record and its partial files. Complete model files stay in the Model Library.`,
      );
      if (!confirmed) {
        return;
      }
      setModelLibraryBusy(`job-delete:${job.id}`);
      try {
        const result = await fetchJson(modelLibraryPath("jobs"), {
          method: "DELETE",
          headers: {
            "Content-Type": "application/json",
          },
          body: JSON.stringify({ job_id: job.id }),
        });
        if (result?.status === "queued") {
          showSuccess(result.message || "The node deletes the downloaded files.");
        }
        await refreshModelLibrary();
      } finally {
        setModelLibraryBusy("");
      }
    });
  }
  function scheduleRefresh(planeName) {
    if (refreshTimerRef.current) {
      clearTimeout(refreshTimerRef.current);
    }
    refreshTimerRef.current = setTimeout(() => {
      refreshTimerRef.current = null;
      if (fullRefreshInFlightRef.current) {
        scheduleRefresh(planeName);
        return;
      }
      refreshAll(planeName);
    }, REFRESH_DEBOUNCE_MS);
  }
  async function executePlaneAction(action, planeName = selectedPlane) {
    if (!planeName) {
      return;
    }
    setActionBusy(action);
    setActionError(null);
    try {
      if (action === "delete") {
        await fetchJson(planePath(planeName), { method: "DELETE" });
      } else {
        await fetchJson(planePath(planeName, action), { method: "POST" });
      }
      setPendingOperation({
        kind: action === "restart" ? "start" : action,
        planeName,
        startedAt: new Date().toISOString(),
      });
      if (action === "delete") {
        if (routePlane === planeName) {
          navigate(pagePath("planes"));
        }
        selectedPlaneRef.current = "";
        setSelectedPlane("");
        setPlaneDetail(null);
        setHostObservations(null);
        await refreshAll("");
        return;
      }
      await refreshAll(planeName);
    } catch (error) {
      if (error.payload?.plane_state) {
        // The action failed, but it changed the state of the plane.
        await refreshAll(planeName);
      }
      setActionError({ planeName, text: error.message || String(error) });
    } finally {
      setActionBusy("");
    }
  }
  function openPlaneEditor(mode, planeName = "", step = "") {
    navigate(planeEditorPath(mode, planeName, step));
  }
  function closePlaneEditor() {
    const target = planeDialog.mode === "edit" && planeDialog.planeName
      ? planePagePath(planeDialog.planeName)
      : pagePath("planes");
    setPlaneDialog(EMPTY_PLANE_DIALOG);
    navigate(target);
  }
  async function loadPlaneSchema() {
    try {
      const [schema, llm, compute] = await Promise.all([
        fetchJson("/api/v1/plane-editor/schema"),
        fetchJson("/api/v1/plane-editor/templates/llm"),
        fetchJson("/api/v1/plane-editor/templates/compute"),
      ]);
      return { schema, templates: { llm, compute } };
    } catch (error) {
      if (error.status === 404) {
        return { schemaMissing: true };
      }
      throw error;
    }
  }
  async function loadPlaneHosts() {
    if (Array.isArray(hostdHosts) && hostdHosts.length > 0) {
      return hostdHosts;
    }
    try {
      const payload = await fetchJson(hostdHostsPath());
      const items = Array.isArray(payload.items) ? payload.items : [];
      setHostdHosts(items);
      return items;
    } catch {
      return [];
    }
  }
  async function loadPlaneEditor(mode, planeName = "") {
    setActionError(null);
    try {
      if (mode === "new") {
        const [hosts, contract] = await Promise.all([loadPlaneHosts(), loadPlaneSchema()]);
        const nodes = buildHostNodeOptions([...hosts, ...(Array.isArray(modelLibrary.nodes) ? modelLibrary.nodes : [])]);
        setPlaneDialog({
          ...EMPTY_PLANE_DIALOG,
          ...contract,
          open: true,
          state: contract.templates ? newPlaneState(
            contract.templates.llm,
            chooseDefaultPlaneNode(nodes, "execution"),
            chooseDefaultPlaneNode(nodes, "storage"),
          ) : null,
        });
        return;
      }
      const payload =
        planeName === selectedPlane && planeDetail
          ? planeDetail
          : await fetchJson(planePath(planeName));
      const storedState = isDesiredStateV2(payload?.desired_state_v2)
        ? payload.desired_state_v2
        : null;
      setPlaneDialog({
        ...EMPTY_PLANE_DIALOG,
        ...(storedState ? await loadPlaneSchema() : {}),
        open: true,
        mode,
        planeName,
        planeState: payload.planes?.find((plane) => plane.name === planeName)?.state || "",
        state: storedState,
        storedState,
        text: storedState ? "" : JSON.stringify(payload.desired_state || {}, null, 2),
        originalSkillsEnabled: Boolean(storedState?.skills?.enabled),
      });
    } catch (error) {
      setActionError({ planeName, text: error.message || String(error) });
    }
  }
  async function savePlaneDialog() {
    setPlaneDialog((current) => ({ ...current, busy: true, error: "", serverErrors: [], showValidation: true }));
    try {
      const desiredState = planeDialog.state
        ? toRequestJson(planeDialog.state)
        : JSON.parse(planeDialog.text);
      if (!desiredState?.plane_name) {
        throw new Error("plane_name is required.");
      }
      if (planeDialog.mode === "edit" && desiredState.plane_name !== planeDialog.planeName) {
        throw new Error("Plane rename is not supported in edit mode.");
      }
      // A form edit of a stored plane sends only the changed fields, so the
      // stored fields that the form does not show stay as they are.
      const patch = planeDialog.storedState
        ? buildMergePatch(planeDialog.storedState, desiredState)
        : null;
      if (patch && Object.keys(patch).length === 0) {
        throw new Error("No changes to save.");
      }
      const requestBody = patch
        ? { patch }
        : isDesiredStateV2(desiredState)
          ? { desired_state_v2: desiredState }
          : { desired_state: desiredState };
      const check = await fetchJson("/api/v1/plane-editor/validation", {
        method: "POST",
        body: JSON.stringify({
          ...requestBody,
          ...(planeDialog.mode === "edit" ? { plane_name: planeDialog.planeName } : {}),
        }),
      });
      if (!check.valid) {
        setPlaneDialog((current) => ({ ...current, busy: false, serverErrors: check.errors }));
        return;
      }
      if (
        planeDialog.mode === "edit" &&
        planeDialog.originalSkillsEnabled &&
        !Boolean(desiredState?.skills?.enabled)
      ) {
        const confirmed = await confirm({
          title: "Disable Skills",
          message: "Disable Skills for this plane? The dedicated skills service and its stored data will be removed on rollout.",
          confirmLabel: "Disable Skills",
          danger: true,
        });
        if (!confirmed) {
          setPlaneDialog((current) => ({ ...current, busy: false }));
          return;
        }
      }
      const method = patch ? "PATCH" : planeDialog.mode === "edit" ? "PUT" : "POST";
      const path =
        planeDialog.mode === "edit"
          ? planePath(planeDialog.planeName)
          : "/api/v1/planes";
      const saved = await fetchJson(path, {
        method,
        headers: {
          "Content-Type": "application/json",
        },
        body: JSON.stringify(requestBody),
      });
      const restartRequired = Boolean(saved.restart_required);
      await refreshSkillsFactory();
      const skillsEnabledNow = Boolean(desiredState?.skills?.enabled);
      const skillsJustEnabled =
        planeDialog.mode === "edit" &&
        !planeDialog.originalSkillsEnabled &&
        skillsEnabledNow;
      const shouldAutoRestartForSkills = restartRequired && skillsJustEnabled;
      const shouldOfferRestart = restartRequired && !shouldAutoRestartForSkills;
      let restartAccepted = shouldAutoRestartForSkills;
      if (shouldOfferRestart) {
        restartAccepted = await confirm({
          title: "Restart plane",
          message: "This plane is currently running. The updated desired state is staged in the controller and requires a restart to take effect. Restart the plane now?",
          confirmLabel: "Restart now",
          cancelLabel: "Restart later",
        });
      }
      setPlaneDialog(EMPTY_PLANE_DIALOG);
      navigate(planePagePath(desiredState.plane_name));
      if (restartAccepted) {
        await executePlaneAction("restart", desiredState.plane_name);
        return;
      }
      await refreshAll(desiredState.plane_name);
    } catch (error) {
      setPlaneDialog((current) => ({
        ...current,
        busy: false,
        error: error.message || String(error),
      }));
    }
  }
  function stopChatStream() {
    if (chatAbortRef.current) {
      chatAbortRef.current.abort();
      chatAbortRef.current = null;
    }
    setChatBusy(false);
  }
  function handleChatInputKeyDown(event) {
    if (event.key !== "Enter" || event.shiftKey) {
      return;
    }
    event.preventDefault();
    if (!chatBusy && chatInput.trim()) {
      sendChatPrompt();
    }
  }
  async function sendChatPrompt() {
    if (!selectedPlane || !chatInput.trim() || chatBusy) {
      return;
    }
    const prompt = chatInput.trim();
    const userMessage = {
      id: `user-${Date.now()}`,
      role: "user",
      content: prompt,
    };
    const assistantId = `assistant-${Date.now() + 1}`;
    const nextMessages = [...chatMessages, userMessage];
    setChatMessages([
      ...nextMessages,
      {
        id: assistantId,
        role: "assistant",
        content: "",
        metrics: null,
        error: "",
        session: null,
        browsing: null,
        enrichment: null,
      },
    ]);
    setChatInput("");
    setChatError("");
    setChatBusy(true);

    const controller = new AbortController();
    chatAbortRef.current = controller;
    const startedAt = performance.now();
    try {
      const response = await fetch(interactionPath(selectedPlane, "chat/completions/stream"), {
        method: "POST",
        headers: {
          Accept: "text/event-stream",
          "Content-Type": "application/json",
        },
        body: JSON.stringify({
          stream: true,
          preferred_language: chatLanguage,
          messages: nextMessages.map((item) => ({
            role: item.role,
            content: item.content,
          })),
        }),
        signal: controller.signal,
      });
      if (!response.ok) {
        const payload = await response.json().catch(() => ({}));
        reportUnauthorized(response.status, payload);
        throw new Error(
          payload?.message || payload?.error?.message || response.statusText,
        );
      }

      await consumeEventStream(response, ({ event, data }) => {
        if (data === "[DONE]") {
          return;
        }
        if (!data) {
          return;
        }
        const payload = JSON.parse(data);
        if (event === "session_started") {
          setChatMessages((current) =>
            current.map((item) =>
              item.id === assistantId
                ? {
                    ...item,
                    browsing: payload.browsing || item.browsing || null,
                    session: {
                      ...(item.session || {}),
                      status: "in_progress",
                    },
                  }
                : item,
            ),
          );
          return;
        }
        if (event === "segment_started") {
          setChatMessages((current) =>
            current.map((item) =>
              item.id === assistantId
                ? {
                    ...item,
                    session: {
                      ...(item.session || {}),
                      segmentCount: Math.max(
                        item.session?.segmentCount || 0,
                        (payload.segment_index ?? 0) + 1,
                      ),
                      status: "in_progress",
                    },
                  }
                : item,
            ),
          );
          return;
        }
        if (event === "continuation_started") {
          setChatMessages((current) =>
            current.map((item) =>
              item.id === assistantId
                ? {
                    ...item,
                    session: {
                      ...(item.session || {}),
                      continuationCount: payload.continuation_index ?? 0,
                      status: "in_progress",
                      stopReason: payload.reason || "",
                    },
                  }
                : item,
            ),
          );
          return;
        }
        if (event === "delta") {
          setChatMessages((current) =>
            current.map((item) =>
              item.id === assistantId
                ? { ...item, content: `${item.content}${payload.delta || ""}` }
                : item,
            ),
          );
          return;
        }
        if (event === "segment_complete") {
          setChatMessages((current) =>
            current.map((item) =>
              item.id === assistantId
                ? {
                    ...item,
                    session: {
                      ...(item.session || {}),
                      lastSegmentFinishReason: payload.finish_reason || "",
                      segmentCount: Math.max(
                        item.session?.segmentCount || 0,
                        (payload.segment_index ?? 0) + 1,
                      ),
                    },
                  }
                : item,
            ),
          );
          return;
        }
        if (event === "session_complete" || event === "complete") {
          const session = payload.session || payload;
          const latencyMs =
            payload.latency_ms ??
            Math.max(1, Math.round(performance.now() - startedAt));
          const usage = payload.usage || session.usage || {};
          const completionTokens = usage.completion_tokens ?? 0;
          const totalTokens = usage.total_tokens ?? 0;
          const tokensPerSecond =
            latencyMs > 0 ? (completionTokens / (latencyMs / 1000)) : 0;
          setChatMessages((current) =>
            current.map((item) =>
              item.id === assistantId
                ? {
                    ...item,
                    browsing: payload.browsing || session.browsing || item.browsing || null,
                    enrichment: buildChatEnrichmentMeta(payload, session, item.enrichment),
                    metrics: {
                      latencyMs,
                      completionTokens,
                      totalTokens,
                      tokensPerSecond,
                    },
                    session: {
                      ...(item.session || {}),
                      status:
                        payload.completion_status ||
                        session.status ||
                        "completed",
                      stopReason:
                        payload.stop_reason ||
                        session.stop_reason ||
                        "",
                      continuationCount:
                        payload.continuation_count ??
                        session.continuation_count ??
                        0,
                      segmentCount:
                        payload.segment_count ??
                        session.segment_count ??
                        item.session?.segmentCount ??
                        1,
                    },
                  }
                : item,
            ),
          );
          return;
        }
        if (event === "session_failed") {
          const message = payload.message || "Semantic completion session failed.";
          setChatError(message);
          setChatMessages((current) =>
            current.map((item) =>
              item.id === assistantId
                ? {
                    ...item,
                    error: message,
                    browsing: payload.browsing || payload.session?.browsing || item.browsing || null,
                    enrichment: buildChatEnrichmentMeta(payload, payload.session || {}, item.enrichment),
                    session: {
                      ...(item.session || {}),
                      status: payload.status || "failed",
                      stopReason: payload.message || "",
                      continuationCount: payload.continuation_count ?? 0,
                      segmentCount: payload.segment_count ?? item.session?.segmentCount ?? 0,
                    },
                  }
                : item,
            ),
          );
        }
      });
    } catch (error) {
      if (controller.signal.aborted) {
        setChatMessages((current) =>
          current.map((item) =>
            item.id === assistantId
              ? { ...item, error: "Stream stopped by operator." }
              : item,
          ),
        );
      } else {
        const message = error.message || String(error);
        setChatError(message);
        setChatMessages((current) =>
          current.map((item) =>
            item.id === assistantId ? { ...item, error: message } : item,
          ),
        );
      }
    } finally {
      if (chatAbortRef.current === controller) {
        chatAbortRef.current = null;
      }
      setChatBusy(false);
    }
  }
  useEffect(() => {
    const token = authForm.inviteToken.trim();
    if (authMode !== "register" || !token) {
      setInviteLookup(null);
      return undefined;
    }
    let cancelled = false;
    // The operator can type the token, so wait until the input is stable.
    const timer = window.setTimeout(() => {
      fetchJson(`/api/v1/auth/invite/${encodeURIComponent(token)}`)
        .then((payload) => ({
          valid: payload.valid === true,
          kind: payload.invite?.kind || "registration",
          username: payload.invite?.username || "",
        }))
        .catch((error) => (error?.status === 404 ? { valid: false, kind: "", username: "" } : null))
        .then((lookup) => {
          if (!cancelled) {
            setInviteLookup(lookup);
          }
        });
    }, 250);
    return () => {
      cancelled = true;
      window.clearTimeout(timer);
    };
  }, [authMode, authForm.inviteToken]);
  useEffect(() => {
    refreshAuthState()
      .then((nextAuth) => {
        if (!nextAuth.authenticated) {
          return;
        }
        return Promise.all([
          refreshAll(initialPlane),
          refreshModelLibrary().catch(() => {}),
          refreshHuggingFaceAuth(),
          refreshTrainingJobs().catch(() => {}),
          refreshSkillsFactory().catch(() => {}),
          refreshAccessData(),
        ]);
      })
      .catch((error) => {
        setAuthState((current) => ({ ...current, loading: false }));
        setAuthError(error.message || String(error));
      });
    return () => {
      if (refreshTimerRef.current) {
        clearTimeout(refreshTimerRef.current);
      }
    };
  }, []);
  useEffect(() => {
    if (!authState.authenticated) {
      return undefined;
    }
    const refreshDelay = selectedPage === "overview" || selectedPage === "nodes" ? FLEET_REFRESH_MS : AUTO_REFRESH_MS;
    const timer = setInterval(() => {
      if (fullRefreshInFlightRef.current) {
        return;
      }
      if (selectedPlane && selectedPage === "planes") {
        const selectedPlaneDetailLoaded =
          planeDetail?.plane_name === selectedPlane ||
          (planeDetail?.planes || []).some((item) => item?.name === selectedPlane);
        if (selectedPlaneDetailLoaded) {
          refreshSelectedPlaneLive(selectedPlane);
        } else {
          refreshAll(selectedPlane);
        }
        return;
      }
      refreshAll(selectedPlane);
    }, refreshDelay);
    return () => clearInterval(timer);
  }, [authState.authenticated, selectedPlane, selectedPage, planeDetail]);
  useEffect(() => {
    const stays = authState.authenticated && selectedPage === "planes";
    setActionError((error) => stays && error?.planeName === routePlane ? error : null);
  }, [authState.authenticated, routePlane, selectedPage]);
  useEffect(() => {
    globalHostObservationsRef.current = globalHostObservations;
  }, [globalHostObservations]);
  useEffect(() => {
    if (!authState.authenticated || selectedPage !== "knowledge") {
      return undefined;
    }
    refreshKnowledgeVaultGraph();
    const timer = setInterval(() => {
      if (!document.hidden) refreshKnowledgeVaultGraph();
    }, 60000);
    return () => { clearInterval(timer); knowledgeGraphReadRef.current?.abort(); knowledgeGraphReadRef.current = null; };
  }, [authState.authenticated, selectedPage]);
  useEffect(() => {
    if (!authState.authenticated || !selectedPlane || selectedTab !== "knowledge") {
      return;
    }
    refreshPlaneKnowledge();
  }, [authState.authenticated, selectedPlane, selectedTab, planeDetail]);
  // A finished deletion changes the catalog. A failed one also shows its reason.
  useEffect(() => {
    const open = openModelDeletions.current;
    const jobs = modelLibrary.jobs || [];
    jobs.filter(isActiveModelDeletion).forEach((job) => open.add(job.id));
    const ended = jobs.filter((job) => open.has(job.id) && !isActiveModelDeletion(job));
    if (ended.length === 0) {
      return;
    }
    ended.forEach((job) => open.delete(job.id));
    const failed = ended.find((job) => job.status === "failed");
    if (failed) {
      showError(`The deletion of ${failed.model_id} failed. ${failed.error_message}`);
    }
    refreshModelLibrary().catch(showError);
  }, [modelLibrary.jobs]);
  const hasActiveModelJobsForPolling = Array.isArray(modelLibrary.jobs)
    ? modelLibrary.jobs.some((job) => {
        const status = String(job?.status || "").toLowerCase();
        return status === "queued" || status === "running" || status === "stopping";
      })
    : false;
  const hasActiveTrainingJobsForPolling = Array.isArray(trainingJobs)
    ? trainingJobs.some((job) => {
        const status = String(job?.status || "").toLowerCase();
        return status === "queued" || status === "running" || status === "stopping";
      })
    : false;
  useEffect(() => {
    if (!authState.authenticated) {
      return undefined;
    }
    if (!hasActiveModelJobsForPolling) {
      return undefined;
    }
    const timer = setInterval(() => {
      if (selectedPage === "models") {
        refreshModelLibraryJobs().catch(() => {});
        return;
      }
      refreshModelLibrary().catch(() => {});
    }, selectedPage === "models" ? MODEL_LIBRARY_ACTIVE_POLL_MS : MODEL_LIBRARY_BACKGROUND_POLL_MS);
    return () => clearInterval(timer);
  }, [authState.authenticated, hasActiveModelJobsForPolling, selectedPage]);
  useEffect(() => {
    if (!authState.authenticated || !hasActiveTrainingJobsForPolling ||
        (selectedPage === "training" && trainingView === "workflow")) {
      return undefined;
    }
    const timer = setInterval(() => {
      refreshTrainingJobs().catch(() => {});
    }, selectedPage === "training" ? MODEL_LIBRARY_ACTIVE_POLL_MS : MODEL_LIBRARY_BACKGROUND_POLL_MS);
    return () => clearInterval(timer);
  }, [authState.authenticated, hasActiveTrainingJobsForPolling, selectedPage, trainingView]);
  useEffect(() => {
    if (eventSourceRef.current) {
      eventSourceRef.current.close();
      eventSourceRef.current = null;
    }
    setStreamHealthy(false);
    return undefined;
  }, [authState.authenticated]);
  useEffect(() => {
    if (!authState.authenticated) {
      if (telemetrySourceRef.current) {
        telemetrySourceRef.current.close();
        telemetrySourceRef.current = null;
      }
      setTelemetryHealthy(false);
      return undefined;
    }

    let stopped = false;
    const applyFrames = (frames, parseMs = 0) => {
      const applyStartedAt = performance.now();
      const receivedAtMs = Date.now();
      const validFrames = enrichTelemetryFrames(frames, receivedAtMs, parseMs);
      if (validFrames.length === 0) {
        return;
      }
      const reduceStartedAt = performance.now();
      const globalResult = reduceTelemetryStore(globalTelemetryStoreRef.current, validFrames);
      const reduceMs = performance.now() - reduceStartedAt;
      if (globalResult.changed) {
        globalTelemetryStoreRef.current = globalResult.store;
      }
      const mergedGlobal = globalResult.acceptedFrames.length > 0
        ? mergeTelemetryIntoObservationPayload(
            globalHostObservationsRef.current,
            globalResult.acceptedFrames,
          )
        : globalHostObservationsRef.current;
      const globalChanged = mergedGlobal !== globalHostObservationsRef.current;
      if (globalChanged) {
        globalHostObservationsRef.current = mergedGlobal;
        setGlobalHostObservations(mergedGlobal);
      }
      if (selectedPlaneRef.current) {
        const planeReduceStartedAt = performance.now();
        const planeResult = reduceTelemetryStore(
          planeTelemetryStoreRef.current,
          validFrames,
          selectedPlaneRef.current,
        );
        const planeReduceMs = performance.now() - planeReduceStartedAt;
        if (planeResult.changed) {
          planeTelemetryStoreRef.current = planeResult.store;
        }
        setHostObservations((current) =>
          mergeTelemetryIntoObservationPayload(
            current,
            selectTelemetryFrames(planeTelemetryStoreRef.current),
            selectedPlaneRef.current,
          ),
        );
        const nextPlaneLatency = buildTelemetryBrowserLatency({
          frames: validFrames,
          receivedAtMs,
          parseMs,
          reduceMs: planeReduceMs,
          applyStartedAt,
          acceptedFrames: planeResult.acceptedFrames.length,
        });
        planeTelemetryStoreRef.current = updateTelemetryBrowserLatency(
          planeTelemetryStoreRef.current,
          nextPlaneLatency,
        );
      }
      const nextGlobalLatency = buildTelemetryBrowserLatency({
        frames: globalResult.acceptedFrames,
        receivedAtMs,
        parseMs,
        reduceMs,
        applyStartedAt,
        acceptedFrames: globalResult.acceptedFrames.length,
      });
      globalTelemetryStoreRef.current = updateTelemetryBrowserLatency(
        globalTelemetryStoreRef.current,
        nextGlobalLatency,
      );
      setTelemetryBrowserLatency(nextGlobalLatency);
      if (!globalChanged) {
        return;
      }
      const globalItems = hostObservationItemsFromPayload(mergedGlobal);
      const serverSummary = summarizeGlobalObservations(globalItems);
      setMetricHistory((current) =>
        appendMetricHistory(
          current,
          buildServerMetricSamples(serverSummary, globalItems.length),
          Date.now(),
        ),
      );
    };
    const applySnapshotPayload = (payload) => {
      globalTelemetryStoreRef.current = applyTelemetrySnapshotMetadata(
        globalTelemetryStoreRef.current,
        payload,
      );
      if (selectedPlaneRef.current) {
        planeTelemetryStoreRef.current = applyTelemetrySnapshotMetadata(
          planeTelemetryStoreRef.current,
          payload,
        );
      }
      applyFrames(
        telemetryFramesFromSnapshot(payload),
        Number(payload?.__telemetry_browser_parse_ms || 0),
      );
    };

    fetchJson(queryPath("/api/v1/telemetry/snapshot", { history_seconds: 120 }))
      .then((payload) => {
        if (stopped) {
          return;
        }
        applySnapshotPayload(payload);
      })
      .catch((error) => {
        if (error?.status === 401) {
          handleUnauthorized();
        }
      });

    const source = new EventSource(
      queryPath("/api/v1/live/stream", {
        limit: EVENT_LIMIT,
        since_sequence: globalTelemetryStoreRef.current?.latestSequence || undefined,
      }),
    );
    telemetrySourceRef.current = source;
    setTelemetryHealthy(false);
    setStreamHealthy(false);

    source.onopen = () => {
      setTelemetryHealthy(true);
      setStreamHealthy(true);
    };
    source.onerror = () => {
      setTelemetryHealthy(false);
      setStreamHealthy(false);
    };
    const handleRefreshEvent = (event) => {
      setLastEventName((event.type || "message").replace(/^events\./, ""));
      scheduleRefresh(selectedPlaneRef.current);
    };
    for (const eventName of REFRESH_EVENT_NAMES) {
      source.addEventListener(`events.${eventName}`, handleRefreshEvent);
    }
    source.addEventListener("telemetry.snapshot", (event) => {
      try {
        const { payload, parseMs } = parseTelemetryEventPayload(event);
        payload.__telemetry_browser_parse_ms = parseMs;
        applySnapshotPayload(payload);
      } catch (_) {
        setTelemetryHealthy(false);
      }
    });
    source.addEventListener("telemetry.node", (event) => {
      try {
        const { payload: frame, parseMs } = parseTelemetryEventPayload(event);
        applyFrames([frame], parseMs);
      } catch (_) {
        setTelemetryHealthy(false);
      }
    });

    return () => {
      for (const eventName of REFRESH_EVENT_NAMES) {
        source.removeEventListener(`events.${eventName}`, handleRefreshEvent);
      }
      stopped = true;
      source.close();
      if (telemetrySourceRef.current === source) {
        telemetrySourceRef.current = null;
      }
    };
  }, [authState.authenticated]);
  useEffect(() => {
    if (!authState.authenticated || telemetryHealthy) {
      return undefined;
    }
    const timer = setInterval(() => {
      fetchJson(queryPath("/api/v1/telemetry/snapshot", { history_seconds: 0 }))
        .then((payload) => {
          const frames = Array.isArray(payload?.nodes) ? payload.nodes : [];
          globalTelemetryStoreRef.current = applyTelemetrySnapshotMetadata(
            globalTelemetryStoreRef.current,
            payload,
          );
          const globalResult = reduceTelemetryStore(globalTelemetryStoreRef.current, frames);
          if (!globalResult.changed && !selectedPlaneRef.current) {
            return;
          }
          if (globalResult.changed) {
            globalTelemetryStoreRef.current = globalResult.store;
          }
          const mergedGlobal = globalResult.acceptedFrames.length > 0
            ? mergeTelemetryIntoObservationPayload(
                globalHostObservationsRef.current,
                globalResult.acceptedFrames,
              )
            : globalHostObservationsRef.current;
          if (mergedGlobal !== globalHostObservationsRef.current) {
            globalHostObservationsRef.current = mergedGlobal;
            setGlobalHostObservations(mergedGlobal);
          }
          const nextGlobalLatency = {
            receivedAtMs: Date.now(),
            receiveDelayMs: maxTelemetryReceiveDelayMs(
              latestTelemetryFramesByNode(globalResult.acceptedFrames),
            ),
            parseMs: 0,
            reduceMs: 0,
            applyMs: 0,
            acceptedFrames: globalResult.acceptedFrames.length,
          };
          globalTelemetryStoreRef.current = updateTelemetryBrowserLatency(
            globalTelemetryStoreRef.current,
            nextGlobalLatency,
          );
          setTelemetryBrowserLatency(nextGlobalLatency);
          if (selectedPlaneRef.current) {
            planeTelemetryStoreRef.current = applyTelemetrySnapshotMetadata(
              planeTelemetryStoreRef.current,
              payload,
            );
            const planeResult = reduceTelemetryStore(
              planeTelemetryStoreRef.current,
              frames,
              selectedPlaneRef.current,
            );
            if (planeResult.changed) {
              planeTelemetryStoreRef.current = planeResult.store;
            }
            setHostObservations((current) =>
              mergeTelemetryIntoObservationPayload(
                current,
                selectTelemetryFrames(planeTelemetryStoreRef.current),
                selectedPlaneRef.current,
              ),
            );
          }
        })
        .catch(() => {});
    }, AUTO_REFRESH_MS);
    return () => clearInterval(timer);
  }, [authState.authenticated, telemetryHealthy]);
  useEffect(() => {
    setSelectedTab("status");
    setChatMessages([]);
    setChatError("");
    setPlaneKnowledge((current) => ({
      ...current,
      results: [],
      graph: { nodes: [], edges: [], warnings: [] },
      error: "",
    }));
    if (chatAbortRef.current) {
      chatAbortRef.current.abort();
      chatAbortRef.current = null;
    }
    setChatBusy(false);
  }, [selectedPlane]);
  useEffect(() => {
    if (!draggingDivider) {
      return undefined;
    }
    function handleMouseMove(event) {
      const container = interactionSplitRef.current;
      if (!container) {
        return;
      }
      const bounds = container.getBoundingClientRect();
      const offset = event.clientX - bounds.left;
      const nextWidth = Math.min(58, Math.max(24, (offset / bounds.width) * 100));
      setInteractionPaneWidth(nextWidth);
    }
    function handleMouseUp() {
      setDraggingDivider(false);
    }
    window.addEventListener("mousemove", handleMouseMove);
    window.addEventListener("mouseup", handleMouseUp);
    return () => {
      window.removeEventListener("mousemove", handleMouseMove);
      window.removeEventListener("mouseup", handleMouseUp);
    };
  }, [draggingDivider]);
  useEffect(() => {
    if (routePlane === selectedPlaneRef.current) {
      return;
    }
    selectedPlaneRef.current = routePlane;
    setSelectedPlane(routePlane);
    setSelectedTab("status");
    if (authState.authenticated) {
      refreshAll(routePlane);
    }
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [routePlane]);
  const desiredState = planeDetail?.desired_state || null;
  const desiredStateV2 = planeDetail?.desired_state_v2 || null;
  const matchesSelectedPlane = (item) =>
    item?.name === selectedPlane || item?.plane_name === selectedPlane;
  const planeRecord =
    planeDetail?.planes?.find(matchesSelectedPlane) ||
    dashboard?.planes?.find(matchesSelectedPlane) ||
    planes.find(matchesSelectedPlane) ||
    (selectedPlane ? { name: selectedPlane, plane_name: selectedPlane } : null) ||
    null;
  const planeMode =
    dashboard?.plane?.plane_mode ||
    desiredState?.plane_mode ||
    planeRecord?.plane_mode ||
    "compute";
  const llmPlane = planeMode === "llm";
  const skillsEnabled =
    Boolean(desiredStateV2?.skills?.enabled) || Boolean(desiredState?.skills?.enabled);
  const browsingEnabled =
    Boolean(desiredStateV2?.webgateway?.enabled) ||
    Boolean(desiredStateV2?.browsing?.enabled) ||
    Boolean(desiredState?.webgateway?.enabled) ||
    Boolean(desiredState?.browsing?.enabled);
  const knowledgeEnabled =
    Boolean(desiredStateV2?.knowledge?.enabled) || Boolean(desiredState?.knowledge?.enabled);
  const officeEnabled = llmPlane && Boolean(desiredStateV2?.office?.enabled);
  const selectedKnowledgeIds = selectedKnowledgeIdsFromDesiredState(desiredStateV2 || desiredState);
  const knowledgeContextPolicy = knowledgeContextPolicyFromDesiredState(desiredStateV2 || desiredState);
  const dashboardSkillsSummary = dashboard?.skills || {
    enabled: skillsEnabled,
    enabled_count: 0,
    total_count: 0,
  };
  const dashboardBrowsingSummary = dashboard?.browsing || {
    browsing_enabled: browsingEnabled,
    browsing_ready: false,
    browser_session_enabled: false,
    reason: browsingEnabled ? "pending" : "browsing_disabled",
  };
  const formattedSkillsSummary =
    formatPlaneDashboardSkillsSummary(dashboardSkillsSummary);
  const browsingSummaryValue = dashboardBrowsingSummary?.browsing_ready
    ? "ready"
    : browsingEnabled
      ? "enabled"
      : "disabled";
  const browsingSummaryMeta = browsingEnabled
    ? `${dashboardBrowsingSummary?.browser_session_enabled ? "browser on" : "browser off"} / ${
        dashboardBrowsingSummary?.reason || "pending"
      }`
    : "disabled";
  const registryPeerLinks = buildPeerLinksFromHostRegistry(hostdHosts);
  const dashboardPeerLinkItems = Array.isArray(dashboard?.peer_links?.items)
    ? dashboard.peer_links.items
    : [];
  const dashboardPeerLinkDiagnostics = Array.isArray(dashboard?.peer_links?.unregistered_items)
    ? dashboard.peer_links.unregistered_items
    : [];
  const rawPeerLinkItems =
    dashboardPeerLinkItems.length > 0 ? dashboardPeerLinkItems : registryPeerLinks.items;
  const splitPeerLinkItems = splitPeerLinksByRegisteredHosts(rawPeerLinkItems, hostdHosts);
  const peerLinkItems = splitPeerLinkItems.registered;
  const registryPeerDiagnostics = (Array.isArray(hostdHosts) ? hostdHosts : []).flatMap((host) =>
    (Array.isArray(host?.unregistered_lan_peers) ? host.unregistered_lan_peers : []).map((peer) => ({
      ...peer,
      observer_node_name: peer?.observer_node_name || hostRegistryNodeName(host),
      peer_node_name: peer?.peer_node_name || "",
      state: peerLinkState(peer),
    })),
  );
  const peerLinkDiagnostics = uniquePeerLinks([
    ...dashboardPeerLinkDiagnostics,
    ...splitPeerLinkItems.unregistered,
    ...registryPeerDiagnostics,
  ]);
  const peerLinkSummary = summarizePeerLinks(peerLinkItems);
  const peerLinkDiagnosticsSummary = {
    ...summarizePeerLinks(peerLinkDiagnostics),
    unregistered:
      Number(dashboard?.peer_links?.summary?.unregistered || 0) || peerLinkDiagnostics.length,
  };
  const chatLanguageOptions = supportedChatLanguageOptions(desiredState, interactionStatus);
  const selectedPlaneApplied =
    Number(planeRecord?.generation || 0) > 0 &&
    Number(planeRecord?.applied_generation || 0) === Number(planeRecord?.generation || 0);
  const interactionReady =
    interactionStatus?.ready === true ||
    (interactionStatus === null &&
      llmPlane &&
      planeRecord?.state === "running" &&
      selectedPlaneApplied);
  const nodeItems = dashboard?.nodes || [];
  const observationItems = hostObservationItemsFromPayload(hostObservations);
  const globalObservationItems = hostObservationItemsFromPayload(globalHostObservations);
  const dashboardHostItems = buildFleetHostItems(globalObservationItems);
  const selectedHostOverview =
    dashboardHostItems.find((host) => host?.node_name === selectedHostNodeName) || null;
  const assignmentItems = dashboard?.assignments?.by_node || [];
  const rolloutItems = rolloutState?.actions || [];
  const rebalanceItems = rebalancePlan?.rebalance_plan || [];
  const diskItems = diskState?.items || [];
  const instances = sortInstances(desiredState?.instances || []);
  const planeLinks = planeLinksFromDesiredState(desiredState, hostdHosts);
  const observedRuntime = deriveObservedRuntime(observationItems, nodeItems);
  const observedInstances = observedRuntime.observedInstances;
  const displayedInstances = observedInstances.length > 0 ? observedInstances : instances;
  const instanceRoleSummary = formatInstanceRoleSummary(displayedInstances);
  const alertSummary = dashboard?.alerts || {
    critical: 0,
    warning: 0,
    booting: 0,
    total: 0,
    items: [],
  };
  const alertItems = Array.isArray(alertSummary.items) ? alertSummary.items : [];
  const runtimeSummary = dashboard?.runtime || {};
  const assignmentSummary = dashboard?.assignments || {};
  const structuredProgress = assignmentSummary.latest_progress || null;
  const inFlightAssignments =
    (assignmentSummary.pending ?? 0) + (assignmentSummary.claimed ?? 0);
  const failedAssignments = assignmentSummary.failed ?? 0;
  const readyNodes =
    observedRuntime.readyNodes > 0 || observationItems.length > 0
      ? observedRuntime.readyNodes
      : runtimeSummary.ready_nodes ?? 0;
  const notReadyNodes =
    observedRuntime.readyNodes > 0 || observationItems.length > 0
      ? observedRuntime.notReadyNodes
      : runtimeSummary.not_ready_nodes ?? 0;
  const displayedInstanceCount =
    observedInstances.length > 0 ? observedInstances.length : dashboard?.plane?.instance_count ?? 0;
  const missingRuntimeNodes = observationItems.filter(
    (observation) =>
      observation?.runtime_status?.available !== true &&
      observation?.instance_runtimes?.available !== true,
  ).length;
  const filteredEvents = events.filter((event) => !isRoutineEvent(event));
  const failedAssignmentMessage =
    alertItems.find((item) => item.kind === "failed-assignment")?.detail ||
    filteredEvents.find(
      (event) => event.category === "host-assignment" && event.event_type === "failed",
    )?.message ||
    "";
  const globalObservationSummary = summarizeGlobalObservations(globalObservationItems);
  const serverHealthyHostsHistory = metricHistory["server.healthy_hosts"] || [];
  const serverCpuLoadHistory = metricHistory["server.cpu_load_1m"] || [];
  const serverGpuVramHistory = metricHistory["server.used_gpu_vram_mb"] || [];
  const serverMemoryHistory = metricHistory["server.used_memory_bytes"] || [];
  const serverCpuTempHistory = metricHistory["server.max_cpu_temp_c"] || [];
  const serverGpuTempHistory = metricHistory["server.max_gpu_temp_c"] || [];
  const serverNetworkTxHistory = metricHistory["server.network_tx_bytes"] || [];
  const serverDiskWriteHistory = metricHistory["server.disk_write_bytes"] || [];
  const planeMetricPrefix = selectedPlane ? `plane.${selectedPlane}` : "";
  const planeReadyNodesHistory = planeMetricPrefix
    ? metricHistory[`${planeMetricPrefix}.ready_nodes`] || []
    : [];
  const planeObservedInstancesHistory = planeMetricPrefix
    ? metricHistory[`${planeMetricPrefix}.observed_instances`] || []
    : [];
  const planeRolloutHistory = planeMetricPrefix
    ? metricHistory[`${planeMetricPrefix}.rollout_actions`] || []
    : [];
  const planeAlertHistory = planeMetricPrefix
    ? metricHistory[`${planeMetricPrefix}.alerts`] || []
    : [];
  const resolvedTelemetryChartData = telemetryChart.historyKey
    ? metricHistory[telemetryChart.historyKey] || []
    : telemetryChart.data;
  const operationProgress = buildOperationProgressModel({
    pendingOperation,
    selectedPlaneName: selectedPlane,
    planeRecord,
    inFlightAssignments,
    failedAssignments,
    failedAssignmentMessage,
    observedInstanceCount: observedInstances.length,
    desiredInstanceCount: instances.length,
    readyNodes,
    structuredProgress,
  });
  const selectedPlaneDeleting = planeRecord?.state === "deleting";
  const currentPlaneDisplayState = planeRecord ? planeDisplayState(planeRecord) : "";
  const currentPlaneDisplayClass = planeRecord ? planeDisplayStateClass(planeRecord) : "is-booting";
  const dashboardSelfServiceSummary = dashboard?.self_services?.summary || {
    total: 0,
    healthy: 0,
    warning: 0,
    critical: 0,
    unknown: 0,
  };
  const dashboardSelfServices = Array.isArray(dashboard?.self_services?.items)
    ? dashboard.self_services.items
    : [];
  const runningPlanes = planes.filter((plane) => plane?.state === "running");
  const runningPlaneCount = runningPlanes.length;
  const usedModelCount = countModelsUsedByRunningPlanes(runningPlanes);
  const activeModelCount = Array.isArray(modelLibrary.items) ? modelLibrary.items.length : 0;
  const visibleModelItems = (modelLibrary.items || []).slice(0, visibleModelCount);
  const hasMoreModelItems = activeModelCount > visibleModelCount;
  const modelLibraryNodes = Array.isArray(modelLibrary.nodes) ? modelLibrary.nodes : [];
  const planeNodeOptions = buildHostNodeOptions([
    ...(Array.isArray(hostdHosts) ? hostdHosts : []),
    ...modelLibraryNodes,
  ]);
  const storageModelNodes = eligibleModelStorageNodes(modelLibraryNodes);
  const modelLibraryJobs = Array.isArray(modelLibrary.jobs) ? modelLibrary.jobs : [];
  const downloadModelJobs = modelLibraryJobs.filter(
    (job) => normalizeModelLibraryJobKind(job?.job_kind) === "download",
  );
  const deletionModelJobs = modelLibraryJobs.filter(
    (job) => normalizeModelLibraryJobKind(job?.job_kind) === "deletion",
  );
  const quantizationModelJobs = modelLibraryJobs.filter(
    (job) => normalizeModelLibraryJobKind(job?.job_kind) === "quantization",
  );
  const modelJobPageCount = Math.max(
    1,
    Math.ceil(downloadModelJobs.length / MODEL_LIBRARY_JOB_PAGE_SIZE),
  );
  const currentModelJobPage = Math.min(modelJobPage, modelJobPageCount - 1);
  const visibleModelJobs = downloadModelJobs.slice(
    currentModelJobPage * MODEL_LIBRARY_JOB_PAGE_SIZE,
    (currentModelJobPage + 1) * MODEL_LIBRARY_JOB_PAGE_SIZE,
  );
  const activeModelJobs = Array.isArray(modelLibrary.jobs)
    ? modelLibrary.jobs.filter((job) => {
        const status = String(job?.status || "").toLowerCase();
        return status !== "" &&
          status !== "completed" &&
          status !== "complete" &&
          status !== "failed" &&
          status !== "stopped";
      }).length
    : 0;
  // The page of another plane does not show the error. A page of all planes names the plane.
  const shownActionError = !actionError || (routePlane && routePlane !== actionError.planeName) ? ""
    : routePlane || !actionError.planeName ? actionError.text
      : `${actionError.planeName}: ${actionError.text}`;
  const modelsNavClass = apiError
    ? "is-critical"
    : activeModelJobs > 0
      ? "is-warning"
      : usedModelCount > 0
        ? "is-healthy"
        : "is-booting";
  const modelsNavLabel = `${usedModelCount} used`;
  const quantizationItems = (modelLibrary.items || [])
    .filter((item) => isModelLibraryBaseGguf(item) || isModelLibraryVllmModelDirectory(item))
    .filter((item) => {
      if (!quantizationSearch.trim()) {
        return true;
      }
      const haystack = [
        item?.name,
        item?.path,
        item?.quantization,
        formatModelLibraryDisplayName(item),
      ]
        .join("\n")
        .toLowerCase();
      return haystack.includes(quantizationSearch.trim().toLowerCase());
    })
    .filter((item) => {
      const normalized = normalizeModelLibraryItemQuantization(item?.quantization);
      if (quantizationFilter === "all") {
        return true;
      }
      if (quantizationFilter === "VLLM_FP8_SCALES") {
        return isModelLibraryVllmModelDirectory(item) || normalized === "VLLM_FP8_SCALES";
      }
      return normalized === quantizationFilter;
    });
  const activeQuantizationJobs = quantizationModelJobs.filter((job) => {
    const status = String(job?.status || "").toLowerCase();
    return status === "queued" || status === "running" || status === "stopping";
  });
  const activeTrainingJobCount = Array.isArray(trainingJobs)
    ? trainingJobs.filter((job) => {
        const status = String(job?.status || "").toLowerCase();
        return status === "queued" || status === "running" || status === "stopping";
      }).length
    : 0;
  const planesNavLabel = `${runningPlaneCount} running`;
  const planesNavMeta = selectedPlane || `${planes.length} registered`;
  const modelsNavMeta = activeModelJobs > 0
    ? `${activeModelJobs} active model job${activeModelJobs === 1 ? "" : "s"}`
    : `${activeModelCount} discovered model${activeModelCount === 1 ? "" : "s"}`;
  const knowledgeGraphSummary = summarizeKnowledgeGraph(knowledgeVaultGraph);
  const knowledgeVaultStatusText = String(knowledgeVaultStatus?.status || "inactive");
  const knowledgeVaultStatusLower = knowledgeVaultStatusText.toLowerCase();
  const knowledgeVaultNavClass = knowledgeVaultGraphError
    ? "is-critical"
    : knowledgeVaultGraphBusy
      ? "is-warning"
      : ["active", "ready", "running", "healthy"].includes(knowledgeVaultStatusLower)
        ? "is-healthy"
        : "is-booting";
  const knowledgeVaultNavMeta = knowledgeVaultStatus?.node_name
    ? `node ${knowledgeVaultStatus.node_name}`
    : `${knowledgeGraphSummary.nodeCount} record${knowledgeGraphSummary.nodeCount === 1 ? "" : "s"}`;
  function handleModelLibraryScroll(event) {
    const node = event.currentTarget;
    if (!hasMoreModelItems) {
      return;
    }
    const remaining = node.scrollHeight - node.scrollTop - node.clientHeight;
    if (remaining <= 72) {
      setVisibleModelCount((current) =>
        Math.min(activeModelCount, current + MODEL_LIBRARY_PAGE_SIZE),
      );
    }
  }
  async function refreshSkillsDialog(planeName = skillsDialog.planeName || selectedPlane) {
    if (!planeName) {
      return;
    }
    setSkillsDialog((current) => ({ ...current, busy: true, error: "" }));
    try {
      const payload = await fetchJson(skillsPath(planeName));
      setSkillsDialog((current) => ({
        ...current,
        open: true,
        planeName,
        items: Array.isArray(payload.skills) ? payload.skills : [],
        busy: false,
        error: "",
      }));
    } catch (error) {
      setSkillsDialog((current) => ({
        ...current,
        open: true,
        planeName,
        busy: false,
        error: error.message || String(error),
      }));
    }
  }
  async function openSkillsDialog(planeName = selectedPlane) {
    setSkillsDialog({
      open: true,
      planeName,
      items: [],
      mode: "",
      form: buildEmptySkillBindingForm(),
      busy: true,
      error: "",
    });
    await refreshSkillsDialog(planeName);
  }
  function startEditSkill(skill) {
    setSkillsDialog((current) => ({
      ...current,
      mode: "edit",
      form: {
        id: skill.id || "",
        enabled: skill.enabled !== false,
        sessionIdsText: renderLineSeparatedValues(skill.session_ids),
        naimLinksText: renderLineSeparatedValues(skill.naim_links),
        allowedEffects: normalizeAllowedEffects(skill.allowed_effects),
      },
      error: "",
    }));
  }
  function cancelEditSkill() {
    setSkillsDialog((current) => ({
      ...current,
      mode: "",
      form: buildEmptySkillBindingForm(),
      error: "",
    }));
  }
  function updateSkillFormField(key, value) {
    setSkillsDialog((current) => ({
      ...current,
      form: {
        ...(current.form || buildEmptySkillBindingForm()),
        [key]: value,
      },
    }));
  }
  // Runs one change of the plane skill bindings, then loads the plane skills again.
  async function changePlaneSkills(request, { resetForm = false } = {}) {
    const planeName = skillsDialog.planeName || selectedPlane;
    if (!planeName) {
      return;
    }
    setSkillsDialog((current) => ({ ...current, busy: true, error: "" }));
    try {
      await request(planeName);
      await refreshSkillsDialog(planeName);
      await refreshSkillsFactory();
      if (resetForm) {
        cancelEditSkill();
      }
    } catch (error) {
      setSkillsDialog((current) => ({
        ...current,
        busy: false,
        error: error.message || String(error),
      }));
    }
  }
  function patchPlaneSkill(planeName, skillId, body) {
    return fetchJson(skillsPath(planeName, encodeURIComponent(skillId)), {
      method: "PATCH",
      body: JSON.stringify(body),
    });
  }
  async function attachSkill(skillId) {
    if (!skillId) {
      return;
    }
    await changePlaneSkills((planeName) =>
      fetchJson(skillsPath(planeName, `${encodeURIComponent(skillId)}/attach`), { method: "POST" }),
    );
  }
  async function saveSkillForm() {
    const skillId = skillsDialog.form?.id;
    if (!skillId) {
      return;
    }
    await changePlaneSkills(
      (planeName) =>
        patchPlaneSkill(planeName, skillId, {
          enabled: Boolean(skillsDialog.form?.enabled),
          session_ids: parseLineSeparatedValues(skillsDialog.form?.sessionIdsText),
          naim_links: parseLineSeparatedValues(skillsDialog.form?.naimLinksText),
          allowed_effects: normalizeAllowedEffects(skillsDialog.form?.allowedEffects),
        }),
      { resetForm: true },
    );
  }
  async function toggleSkill(skill) {
    if (!skill?.id) {
      return;
    }
    await changePlaneSkills((planeName) =>
      patchPlaneSkill(planeName, skill.id, { enabled: !skill.enabled }),
    );
  }
  async function detachSkill(skill) {
    if (!skill?.id) {
      return;
    }
    const planeName = skillsDialog.planeName || selectedPlane;
    const confirmed = await confirm({
      title: "Detach skill",
      message: `Detach ${skill.name || skill.id} from plane ${planeName}? The skill stays in the Skills Factory.`,
      confirmLabel: "Detach",
      danger: true,
    });
    if (!confirmed) {
      return;
    }
    await changePlaneSkills(
      (name) => fetchJson(skillsPath(name, encodeURIComponent(skill.id)), { method: "DELETE" }),
      { resetForm: skillsDialog.form?.id === skill.id },
    );
  }
  async function createFactoryGroup() {
    const seed =
      skillsFactory.selectedGroupPath && !isBuiltinSkillsFactoryGroupPath(skillsFactory.selectedGroupPath)
        ? `${skillsFactory.selectedGroupPath}/`
        : "";
    const path = await prompt("New group path", seed);
    if (path === null) {
      return;
    }
    setSkillsFactory((current) => ({ ...current, busy: true, error: "" }));
    try {
      const created = await fetchJson(skillsFactoryPath("groups"), {
        method: "POST",
        headers: {
          "Content-Type": "application/json",
        },
        body: JSON.stringify({ path }),
      });
      await refreshSkillsFactory();
      setSkillsFactory((current) => ({
        ...current,
        busy: false,
        selectedGroupPath: created.path || current.selectedGroupPath,
      }));
    } catch (error) {
      setSkillsFactory((current) => ({
        ...current,
        busy: false,
        error: error.message || String(error),
      }));
    }
  }
  async function renameFactoryGroup() {
    const fromPath = String(skillsFactory.selectedGroupPath || "");
    if (!fromPath || isBuiltinSkillsFactoryGroupPath(fromPath)) {
      return;
    }
    const toPath = await prompt("Rename group to", fromPath);
    if (toPath === null) {
      return;
    }
    setSkillsFactory((current) => ({ ...current, busy: true, error: "" }));
    try {
      const renamed = await fetchJson(skillsFactoryPath("groups/rename"), {
        method: "POST",
        headers: {
          "Content-Type": "application/json",
        },
        body: JSON.stringify({ from_path: fromPath, to_path: toPath }),
      });
      await refreshSkillsFactory();
      setSkillsFactory((current) => ({
        ...current,
        busy: false,
        selectedGroupPath: renamed.to_path || "",
      }));
    } catch (error) {
      setSkillsFactory((current) => ({
        ...current,
        busy: false,
        error: error.message || String(error),
      }));
    }
  }
  async function deleteFactoryGroup() {
    const path = String(skillsFactory.selectedGroupPath || "");
    if (!path || isBuiltinSkillsFactoryGroupPath(path)) {
      return;
    }
    const confirmed = await confirm(
      `Delete group ${formatSkillGroupPath(path)}? Skills in this group will move to No group.`,
    );
    if (!confirmed) {
      return;
    }
    setSkillsFactory((current) => ({ ...current, busy: true, error: "" }));
    try {
      await fetchJson(skillsFactoryPath("groups/delete"), {
        method: "POST",
        headers: {
          "Content-Type": "application/json",
        },
        body: JSON.stringify({ path }),
      });
      await refreshSkillsFactory();
      setSkillsFactory((current) => ({
        ...current,
        busy: false,
        selectedGroupPath: "",
      }));
    } catch (error) {
      setSkillsFactory((current) => ({
        ...current,
        busy: false,
        error: error.message || String(error),
      }));
    }
  }
  // Deletes a skill from the Skills Factory. Returns true when the skill is deleted.
  async function deleteFactorySkill(skill) {
    if (!skill?.id) {
      return false;
    }
    const confirmed = await confirm({
      title: "Delete skill",
      message: `Delete skill ${skill.name || skill.id} and all of its versions? This detaches it from every plane.`,
      confirmLabel: "Delete",
      danger: true,
    });
    if (!confirmed) {
      return false;
    }
    setSkillsFactory((current) => ({ ...current, busy: true, error: "" }));
    try {
      await fetchJson(skillsFactoryPath(encodeURIComponent(skill.id)), {
        method: "DELETE",
      });
      await refreshSkillsFactory();
      if (skillsDialog.open && skillsDialog.planeName) {
        await refreshSkillsDialog(skillsDialog.planeName);
      }
      if (selectedPlane) {
        await refreshAll(selectedPlane);
      }
      setSkillsFactory((current) => ({ ...current, busy: false }));
      return true;
    } catch (error) {
      setSkillsFactory((current) => ({
        ...current,
        busy: false,
        error: error.message || String(error),
      }));
      return false;
    }
  }
  useEffect(() => {
    const root = modelLibraryListRef.current;
    const target = modelLibraryLoadMoreRef.current;
    if (!root || !target || !hasMoreModelItems) {
      return undefined;
    }
    const observer = new IntersectionObserver(
      (entries) => {
        for (const entry of entries) {
          if (!entry.isIntersecting) {
            continue;
          }
          setVisibleModelCount((current) =>
            Math.min(activeModelCount, current + MODEL_LIBRARY_PAGE_SIZE),
          );
        }
      },
      {
        root,
        rootMargin: "0px 0px 120px 0px",
        threshold: 0.1,
      },
    );
    observer.observe(target);
    return () => observer.disconnect();
  }, [activeModelCount, hasMoreModelItems, visibleModelItems.length]);
  function openPlaneDashboard(planeName) {
    navigate(planePagePath(planeName));
  }
  function buildFleetHostItems(hostItems) {
    const registeredByNode = new Map(
      (hostdHosts || [])
        .filter((host) => host?.node_name)
        .map((host) => [host.node_name, host]),
    );
    const mergedByNode = new Map();
    for (const host of hostItems || []) {
      if (host?.node_name) {
        mergedByNode.set(host.node_name, {
          ...host,
          registry: registeredByNode.get(host.node_name) || null,
        });
      }
    }
    for (const host of hostdHosts || []) {
      if (host?.node_name && !mergedByNode.has(host.node_name)) {
        mergedByNode.set(host.node_name, {
          node_name: host.node_name,
          status: host.session_state || host.registration_state || "registered",
          heartbeat_at: host.last_heartbeat_at || host.last_session_at,
          registry: host,
        });
      }
    }
    const items = [...mergedByNode.values()].sort((left, right) => {
      const leftReady = left?.runtime_status?.available === true ? 0 : 1;
      const rightReady = right?.runtime_status?.available === true ? 0 : 1;
      if (leftReady !== rightReady) {
        return leftReady - rightReady;
      }
      return String(left?.node_name || "").localeCompare(String(right?.node_name || ""));
    });
    return items;
  }
  function normalizedHostRole(host) {
    const registry = host?.registry || host || {};
    return String(registry?.derived_role || "").toLowerCase();
  }
  function isAutoStorageRole(host) {
    return normalizedHostRole(host) === "storage";
  }
  function isManualStorageRole(host) {
    const registry = host?.registry || host || {};
    return registry?.storage_role_enabled === true;
  }
  function isStorageRoleSelected(host) {
    return isAutoStorageRole(host) || isManualStorageRole(host);
  }
  function isStorageRoleEligible(host) {
    const registry = host?.registry || host || {};
    const capacity = registry?.capacity_summary || {};
    return (
      registry?.storage_role_eligible === true ||
      isStorageRoleSelected(host) ||
      Boolean(capacity.storage_root || registry?.storage_root)
    );
  }
  function isKnowledgeVaultServiceActive() {
    const status = String(knowledgeVaultStatus?.status || "").toLowerCase();
    return status !== "" && status !== "stopped" && status !== "deleted";
  }
  function isKnowledgeVaultSelectedForHost(host) {
    const registry = host?.registry || host || {};
    return (
      isKnowledgeVaultServiceActive() &&
      knowledgeVaultStatus?.node_name === registry?.node_name
    );
  }
  function knowledgeVaultServiceLabel(host) {
    if (isKnowledgeVaultSelectedForHost(host)) {
      return `active: ${knowledgeVaultStatus?.status || "unknown"}`;
    }
    if (isKnowledgeVaultServiceActive()) {
      return `assigned to ${knowledgeVaultStatus?.node_name || "another node"}`;
    }
    return "not assigned";
  }
  function nodeRoleLabels(host) {
    const registry = host?.registry || host || {};
    const capacity = registry?.capacity_summary || {};
    const roles = [];
    if (String(registry?.derived_role || "").toLowerCase() === "worker") {
      roles.push("worker");
    }
    if (isStorageRoleSelected(host)) {
      roles.push("storage");
    }
    if (roles.length === 0 && Number(capacity.gpu_count || 0) > 0) {
      roles.push("gpu-capable");
    }
    if (roles.length === 0 && registry?.registration_state === "registered") {
      roles.push("registered");
    }
    return roles.length > 0 ? roles : ["unclassified"];
  }
  function rolePillClass(role) {
    if (role === "worker") {
      return "is-healthy";
    }
    if (role === "storage") {
      return "is-warning";
    }
    if (role === "unclassified") {
      return "is-muted";
    }
    return "is-booting";
  }
  function openHostOverview(nodeName) {
    if (nodeName) {
      navigate(`${pagePath("nodes")}/${encodeURIComponent(nodeName)}`);
    }
  }
  function closeHostOverview() {
    navigate(pagePath("nodes"));
  }
  useEffect(() => {
    const nextDefault =
      normalizeChatLanguage(desiredState?.interaction?.default_response_language) ||
      normalizeChatLanguage(interactionStatus?.default_response_language) ||
      "en";
    const options = supportedChatLanguageOptions(desiredState, interactionStatus);
    const allowed = options.some((option) => option.value === nextDefault)
      ? nextDefault
      : options[0]?.value || "en";
    setChatLanguage((current) => (options.some((option) => option.value === current) ? current : allowed));
  }, [desiredState, interactionStatus]);
  useEffect(() => {
    if (
      modelDownloadForm.targetRoot ||
      modelDownloadForm.targetNodeName ||
      modelDownloadForm.targetSelectionTouched
    ) {
      return;
    }
    const nextDefault = defaultModelDownloadTarget(modelLibrary);
    if (!nextDefault) {
      return;
    }
    setModelDownloadForm((current) => ({
      ...current,
      targetRoot: nextDefault.targetRoot,
      targetNodeName: nextDefault.targetNodeName,
    }));
  }, [
    modelDownloadForm.targetNodeName,
    modelDownloadForm.targetRoot,
    modelDownloadForm.targetSelectionTouched,
    modelLibrary,
  ]);
  useEffect(() => {
    const detectedSourceFormat = modelDownloadForm.sourceRepo.trim()
      ? "model-directory"
      : detectModelSourceFormat(modelDownloadForm.sourceUrls);
    if (modelDownloadForm.formatLocked) {
      return;
    }
    if (modelDownloadForm.format === detectedSourceFormat) {
      return;
    }
    setModelDownloadForm((current) => ({
      ...current,
      format: detectedSourceFormat,
    }));
  }, [
    modelDownloadForm.sourceRepo,
    modelDownloadForm.sourceUrls,
    modelDownloadForm.format,
    modelDownloadForm.formatLocked,
  ]);
  useEffect(() => {
    if (!authState.authenticated) {
      setSshKeys([]);
      return;
    }
    refreshAccessData();
  }, [authState.authenticated, authState.user?.role]);
  useEffect(() => {
    // Not below one page, also for an empty catalog: without rows, the end of the
    // list is in view and the observer loads a second page.
    setVisibleModelCount((current) =>
      Math.max(MODEL_LIBRARY_PAGE_SIZE, Math.min(activeModelCount, current)),
    );
  }, [activeModelCount]);
  useEffect(() => {
    if (
      (!llmPlane && (selectedTab === "interaction" || selectedTab === "knowledge")) ||
      (!officeEnabled && selectedTab === "office")
    ) {
      setSelectedTab("status");
    }
  }, [llmPlane, officeEnabled, selectedTab]);
  useEffect(() => {
    if (selectedTab !== "interaction") {
      return;
    }
    const transcript = chatTranscriptRef.current;
    if (!transcript) {
      return;
    }
    const scrollToBottom = () => {
      if (chatTranscriptEndRef.current) {
        chatTranscriptEndRef.current.scrollIntoView({
          behavior: chatBusy ? "auto" : "smooth",
          block: "end",
        });
        return;
      }
      transcript.scrollTo({
        top: transcript.scrollHeight,
        behavior: chatBusy ? "auto" : "smooth",
      });
    };
    const frame = window.requestAnimationFrame(scrollToBottom);
    return () => window.cancelAnimationFrame(frame);
  }, [chatMessages, chatBusy, chatError, selectedTab]);
  useEffect(() => {
    if (!operationProgress?.complete || operationProgress?.failed) {
      return undefined;
    }
    const timer = setTimeout(() => {
      setPendingOperation(null);
    }, 2500);
    return () => clearTimeout(timer);
  }, [operationProgress?.complete]);

  return {
    accessBusy,
    accessError,
    actionBusy,
    activeModelCount,
    activeModelJobs,
    activeTrainingJobCount,
    activeQuantizationJobs,
    alertItems,
    alertSummary,
    apiError,
    pageError: shownActionError || apiError,
    apiHealthy,
    assignmentItems,
    authBusy,
    authError,
    authForm,
    authMode,
    authState,
    browsingSummaryMeta,
    browsingSummaryValue,
    chatBusy,
    chatError,
    chatInput,
    chatLanguage,
    chatLanguageOptions,
    chatMessages,
    chatTranscriptEndRef,
    chatTranscriptRef,
    closeHostOverview,
    closeQuantizationDialog,
    createFactoryGroup,
    currentModelJobPage,
    dashboard,
    dashboardBrowsingSummary,
    dashboardHostItems,
    delegationEnabled,
    delegationTasks,
    deleteFactoryGroup,
    attachSkill,
    cancelEditSkill,
    deleteFactorySkill,
    detachSkill,
    deleteModelLibraryEntry,
    deleteModelLibraryJob,
    desiredState,
    diskItems,
    displayedInstanceCount,
    displayedInstances,
    deletionModelJobs,
    downloadModelJobs,
    draggingDivider,
    enqueueModelLibraryDownload,
    enqueueModelQuantization,
    executePlaneAction,
    filteredEvents,
    formattedSkillsSummary,
    globalHostObservations,
    globalObservationItems,
    globalObservationSummary,
    handleAddSshKey,
    handleAddUserStorageUser,
    handleBootstrapSubmit,
    handleChatInputKeyDown,
    handleDeleteSshKey,
    handleDeleteUserStorageUser,
    handleLoginSubmit,
    handleLogout,
    handleModelLibraryScroll,
    handleRegisterSubmit,
    handleUnauthorized,
    hasMoreModelItems,
    hideModelLibraryJob,
    hostObservations,
    hostdHosts,
    huggingFaceAuth,
    huggingFaceBusy,
    huggingFaceError,
    huggingFaceToken,
    initialInviteToken,
    instanceRoleSummary,
    instances,
    planeLinks,
    interactionPaneWidth,
    interactionReady,
    interactionSplitRef,
    interactionStatus,
    inviteLookup,
    isAutoStorageRole,
    isKnowledgeVaultSelectedForHost,
    isKnowledgeVaultServiceActive,
    isManualStorageRole,
    isStorageRoleEligible,
    isStorageRoleSelected,
    knowledgeContextPolicy,
    knowledgeEnabled,
    officeEnabled,
    knowledgeGraphSummary,
    knowledgeVaultGraph,
    knowledgeVaultGraphBusy,
    knowledgeVaultGraphError,
    knowledgeVaultNavClass,
    knowledgeVaultNavMeta,
    knowledgeVaultServiceLabel,
    knowledgeVaultStatus,
    knowledgeVaultStatusText,
    lastEventName,
    lastRefreshAt,
    llmPlane,
    missingRuntimeNodes,
    modelDownloadForm,
    modelJobPageCount,
    modelLibrary,
    modelLibraryBusy,
    trainedModelDeletions,
    modelLibraryListRef,
    modelLibraryLoadMoreRef,
    modelsNavClass,
    modelsNavLabel,
    modelsNavMeta,
    modelsTab,
    navigationCollapsed,
    nodeItems,
    nodeRoleLabels,
    notReadyNodes,
    observationItems,
    observedInstances,
    observedRuntime,
    openHostOverview,
    openPlaneDashboard,
    closePlaneEditor,
    loadPlaneEditor,
    loading,
    navigate,
    openPlaneEditor,
    openQuantizationDialog,
    openSkillsDialog,
    openTelemetryChart,
    operationProgress,
    peerLinkDiagnostics,
    peerLinkDiagnosticsSummary,
    peerLinkItems,
    peerLinkSummary,
    planeAlertHistory,
    planeDialog,
    planeKnowledge,
    planeMetricPrefix,
    planeMode,
    planeNodeOptions,
    planeObservedInstancesHistory,
    planeReadyNodesHistory,
    planeRecord,
    planeRolloutHistory,
    planes,
    planesLoaded,
    planesNavLabel,
    planesNavMeta,
    quantizationDialog,
    quantizationFilter,
    quantizationItems,
    quantizationSearch,
    readyNodes,
    rebalanceItems,
    refreshAccessData,
    refreshAuthState,
    refreshAll,
    refreshKnowledgeVaultGraph,
    refreshModelLibrary,
    refreshPlaneKnowledge,
    refreshSkillsDialog,
    refreshSkillsFactory,
    refreshTrainingJobs,
    renameFactoryGroup,
    resolvedTelemetryChartData,
    resumeModelLibraryJob,
    rolePillClass,
    rolloutItems,
    runningPlaneCount,
    runtimeSummary,
    saveHuggingFaceAuth,
    savePlaneDialog,
    saveSkillForm,
    selectedHostOverview,
    selectedKnowledgeIds,
    selectedPage,
    selectedPlane,
    selectedPlaneDeleting,
    selectedTab,
    sendChatPrompt,
    serverCpuLoadHistory,
    serverCpuTempHistory,
    serverDiskWriteHistory,
    serverGpuTempHistory,
    serverGpuVramHistory,
    serverHealthyHostsHistory,
    serverMemoryHistory,
    serverNetworkTxHistory,
    setAuthForm,
    setAuthMode,
    setChatInput,
    setChatLanguage,
    setDraggingDivider,
    setHostKnowledgeVault,
    setHostStorageRole,
    setHuggingFaceError,
    setHuggingFaceToken,
    setModelDownloadForm,
    setModelJobPage,
    setModelsTab,
    setNavigationCollapsed,
    setPlaneDialog,
    setPlaneKnowledge,
    setQuantizationDialog,
    setQuantizationFilter,
    setQuantizationSearch,
    setSelectedTab,
    setSkillsFactory,
    setSshKeyForm,
    setTelemetryChart,
    setTrainingView,
    setUserStorage,
    setUserStorageForm,
    setVisibleModelCount,
    settingsSection,
    skillsDialog,
    skillsEnabled,
    skillsFactory,
    sshKeyForm,
    sshKeys,
    startEditSkill,
    stopChatStream,
    stopModelLibraryJob,
    storageModelNodes,
    streamHealthy,
    telemetryBrowserLatency,
    telemetryChart,
    telemetryHealthy,
    toggleSkill,
    trainingJobs,
    updateSkillFormField,
    userStorage,
    userStorageForm,
    visibleModelItems,
    visibleModelJobs,
  };
}
