import { Component, Suspense, lazy, useEffect } from "react";
import { Navigate, Route, Routes, useLocation } from "react-router";
import { FeedbackProvider, NoticeBanner, useFeedback } from "./app/feedback.jsx";
import { formatTimeOfDay, formatTimestamp } from "./app/format.js";
import { OperatorProvider, useOperator } from "./app/OperatorContext.jsx";
import { ActionIcon } from "./components/ActionIcon.jsx";
import { statusDot } from "./components/common.jsx";
import { TelemetryChartDialog } from "./components/TelemetryChartDialog.jsx";
import OperatorNavigation from "./OperatorNavigation.jsx";
import { AuthShell } from "./pages/AuthShell.jsx";
import { LoginLinkPage } from "./pages/LoginLinkPage.jsx";
import { LoginLinkBanner } from "./components/LoginLinkBanner.jsx";
import { LOGIN_LINK_PATH } from "./app/loginLinks.js";
import { ModelsPage } from "./pages/ModelsPage.jsx";
import { OverviewPage } from "./pages/OverviewPage.jsx";
import { PlaneDetailPage } from "./pages/PlaneDetailPage.jsx";
import { PlanesPage } from "./pages/PlanesPage.jsx";
import { publicPath } from "./publicPath.js";

// Pages outside the first view load on demand.
const AccessPage = lazy(() => import("./pages/AccessPage.jsx").then((module) => ({ default: module.AccessPage })));
const CampusPage = lazy(() => import("./pages/CampusPage.jsx").then((module) => ({ default: module.CampusPage })));
const AddModelPage = lazy(() => import("./pages/AddModelPage.jsx").then((module) => ({ default: module.AddModelPage })));
const KnowledgePage = lazy(() => import("./pages/KnowledgePage.jsx").then((module) => ({ default: module.KnowledgePage })));
const NodesPage = lazy(() => import("./pages/NodesPage.jsx").then((module) => ({ default: module.NodesPage })));
const PlaneEditorPage = lazy(() => import("./pages/PlaneEditorPage.jsx").then((module) => ({ default: module.PlaneEditorPage })));
const SettingsPage = lazy(() => import("./pages/SettingsPage.jsx").then((module) => ({ default: module.SettingsPage })));
const SkillsPage = lazy(() => import("./pages/SkillsPage.jsx").then((module) => ({ default: module.SkillsPage })));
const TrainingPage = lazy(() => import("./pages/TrainingPage.jsx").then((module) => ({ default: module.TrainingPage })));

function LoadingShell() {
  return (
    <div className="app-shell auth-shell">
      <div className="starfield" aria-hidden="true" />
      <main className="auth-layout">
        <section className="panel auth-panel">
          <div className="auth-brand"><img className="brand-mark" src={publicPath("/favicon.svg")} alt="" /><span>NAIM</span></div>
          <div className="panel-header">
            <div>
              <div className="section-label">Protected Access</div>
              <h2>Loading access policy</h2>
            </div>
          </div>
        </section>
      </main>
    </div>
  );
}

function OperatorHeader() {
  const {
    apiError,
    apiHealthy,
    authState,
    lastEventName,
    lastRefreshAt,
    selectedPlane,
    streamHealthy,
    telemetryHealthy,
  } = useOperator();
  const streamLabel = streamHealthy && telemetryHealthy ? "Streams live" : "Streams reconnecting";
  const streamTitle = selectedPlane
    ? `Controller event and telemetry streams; refreshing selected plane ${selectedPlane}.`
    : "Controller event and telemetry streams; refreshing fleet data.";
  return (
    <header className="hero">
      <div className="hero-copy">
        <img className="brand-mark" src={publicPath("/favicon.svg")} alt="" />
        <div>
          <h1>NAIM</h1>
          <p className="hero-text">Models · Compute · Knowledge</p>
        </div>
      </div>
      <div className="hero-meta">
        <div className="meta-card hero-status-card">
          <span className="hero-status-user" title="Signed in as">
            {authState.user?.username || "n/a"}
            <span>{authState.user?.role || "n/a"}</span>
          </span>
          <span className="status-chip" title={apiError || "Controller API status"}>
            {statusDot(apiHealthy ? "is-healthy" : apiError ? "is-critical" : "is-booting")}
            <span>{apiHealthy ? "API" : apiError ? "API error" : "API..."}</span>
          </span>
          <span className="status-chip" title={streamTitle}>
            {statusDot(streamHealthy && telemetryHealthy ? "is-healthy" : selectedPlane ? "is-warning" : "is-booting")}
            <span>{streamLabel}</span>
          </span>
          <span className="hero-status-time hero-status-refresh" title={`Last refresh: ${formatTimestamp(lastRefreshAt)}`}>
            Refresh {formatTimeOfDay(lastRefreshAt)}
          </span>
          <span className="hero-status-time hero-status-event" title={`Last event: ${lastEventName || "none"}`} tabIndex={0}>
            Event {lastEventName || "none"}
          </span>
        </div>
      </div>
    </header>
  );
}

function plural(count, word) {
  return `${count} ${word}${count === 1 ? "" : "s"}`;
}

function NavigationRail() {
  const {
    activeTrainingJobCount,
    authState,
    dashboardHostItems,
    globalObservationSummary,
    knowledgeGraphSummary,
    knowledgeVaultNavClass,
    knowledgeVaultNavMeta,
    modelsNavClass,
    modelsNavLabel,
    modelsNavMeta,
    navigationCollapsed,
    planesNavLabel,
    planesNavMeta,
    runningPlaneCount,
    selectedPage,
    setNavigationCollapsed,
    skillsFactory,
  } = useOperator();
  const planeClass = runningPlaneCount > 0 ? "is-healthy" : "is-booting";
  const nodeClass = globalObservationSummary.healthyNodes > 0 ? "is-healthy" : "is-booting";
  const skillClass = skillsFactory.items.length > 0 ? "is-healthy" : "is-booting";
  const trainingClass = activeTrainingJobCount > 0 ? "is-warning" : "is-booting";
  const badge = (className, text) => <>{statusDot(className)}<span>{text}</span></>;
  return (
    <OperatorNavigation
      collapsed={navigationCollapsed}
      onToggle={() => setNavigationCollapsed((value) => !value)}
      selectedPage={selectedPage}
      Icon={ActionIcon}
      items={[
        { key: "overview", label: "Overview", meta: "Fleet summary and telemetry" },
        { key: "campus", label: "Campus", meta: "Districts, plants and offices" },
        { key: "planes", label: "Planes", meta: planesNavMeta, badgeClass: planeClass, badge: badge(planeClass, planesNavLabel) },
        { key: "models", label: "Models", meta: modelsNavMeta, badgeClass: modelsNavClass, badge: badge(modelsNavClass, modelsNavLabel) },
        { key: "training", label: "Training", meta: "Workflows, runs and results", badgeClass: trainingClass, badge: badge(trainingClass, `${activeTrainingJobCount} active`) },
        { key: "nodes", label: "Nodes", meta: plural(dashboardHostItems.length, "node"), badgeClass: nodeClass, badge: badge(nodeClass, `${globalObservationSummary.healthyNodes} healthy`) },
        { key: "knowledge", label: "Knowledge", meta: knowledgeVaultNavMeta, badgeClass: knowledgeVaultNavClass, badge: badge(knowledgeVaultNavClass, `${knowledgeGraphSummary.nodeCount} items`) },
        { key: "skills", label: "Skills", meta: plural(skillsFactory.items.length, "skill"), badgeClass: skillClass, badge: badge(skillClass, `${skillsFactory.items.length} items`) },
        { key: "access", label: "Access", meta: "Profile, keys and users", badge: <span>{authState.user?.role || "user"}</span> },
        { key: "settings", label: "Settings", meta: "Email, Hugging Face and training" },
      ]}
    />
  );
}

// A page failure shows an error panel; the header and navigation stay usable.
class PageErrorBoundary extends Component {
  constructor(props) {
    super(props);
    this.state = { error: null };
  }

  static getDerivedStateFromError(error) {
    return { error };
  }

  componentDidUpdate(previousProps) {
    if (previousProps.pathname !== this.props.pathname && this.state.error) {
      this.setState({ error: null });
    }
  }

  render() {
    if (this.state.error) {
      return (
        <section className="panel page-panel" aria-labelledby="page-error-title">
          <h2 id="page-error-title">This page could not open</h2>
          <div className="error-banner" role="alert">{this.state.error.message || String(this.state.error)}</div>
        </section>
      );
    }
    return this.props.children;
  }
}

function OperatorRoutes() {
  return (
    <Routes>
      <Route path="/" element={<OverviewPage />} />
      <Route path="/campus" element={<CampusPage />} />
      <Route path="/campus/districts/:district" element={<CampusPage />} />
      <Route path="/planes" element={<PlanesPage />} />
      <Route path="/planes/new" element={<PlaneEditorPage />} />
      <Route path="/planes/:planeName" element={<PlaneDetailPage />} />
      <Route path="/planes/:planeName/edit" element={<PlaneEditorPage />} />
      <Route path="/models" element={<ModelsPage />} />
      <Route path="/models/add" element={<AddModelPage />} />
      <Route path="/training" element={<TrainingPage />} />
      <Route path="/nodes" element={<NodesPage />} />
      <Route path="/nodes/diagnostics" element={<NodesPage tab="diagnostics" />} />
      <Route path="/nodes/:nodeName" element={<NodesPage />} />
      <Route path="/knowledge" element={<KnowledgePage />} />
      <Route path="/skills" element={<SkillsPage />} />
      <Route path="/access" element={<AccessPage />} />
      <Route path="/settings/:section?" element={<SettingsPage />} />
      <Route path="*" element={<Navigate to="/" replace />} />
    </Routes>
  );
}

function OperatorShell() {
  const {
    authState,
    navigationCollapsed,
    resolvedTelemetryChartData,
    setTelemetryChart,
    telemetryChart,
  } = useOperator();
  const { clearNotice } = useFeedback();
  const { pathname } = useLocation();

  useEffect(() => {
    clearNotice();
  }, [pathname, clearNotice]);

  // A login link signs in before the usual sign-in page.
  if (pathname === LOGIN_LINK_PATH) {
    return <LoginLinkPage />;
  }
  if (authState.loading) {
    return <LoadingShell />;
  }
  if (!authState.authenticated) {
    return <AuthShell />;
  }

  return (
    <div className="app-shell">
      <div className="starfield" aria-hidden="true" />
      <OperatorHeader />
      <main className={`main-grid ${navigationCollapsed ? "is-navigation-collapsed" : ""}`}>
        <NavigationRail />
        <div className="page-column">
          <LoginLinkBanner />
          <NoticeBanner />
          <PageErrorBoundary pathname={pathname}>
            <Suspense fallback={<div className="panel page-panel" role="status">Loading page…</div>}>
              <OperatorRoutes />
            </Suspense>
          </PageErrorBoundary>
        </div>
      </main>
      <TelemetryChartDialog
        chart={{ ...telemetryChart, data: resolvedTelemetryChartData }}
        onClose={() =>
          setTelemetryChart({
            open: false,
            title: "",
            meta: "",
            historyKey: "",
            data: [],
            valueFormatter: null,
          })
        }
      />
    </div>
  );
}

export default function App() {
  return (
    <FeedbackProvider>
      <OperatorProvider>
        <OperatorShell />
      </OperatorProvider>
    </FeedbackProvider>
  );
}
