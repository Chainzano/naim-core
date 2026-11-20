import React, { useEffect } from "react";
import { NavLink, useLocation } from "react-router";
import { fetchJson } from "../app/api.js";
import { useOperator } from "../app/OperatorContext.jsx";
import { SETTINGS_SECTIONS, pagePath } from "../app/routes.js";
import { HuggingFaceToken } from "../components/HuggingFaceToken.jsx";
import EmailNotifications from "../EmailNotifications.jsx";

function SettingsSections() {
  return (
    <nav className="page-tabs" aria-label="Settings sections">
      {SETTINGS_SECTIONS.map(([id, title]) => (
        <NavLink key={id} end className="tab-link" to={id === "general" ? pagePath("settings") : `${pagePath("settings")}/${id}`}>
          {title}
        </NavLink>
      ))}
    </nav>
  );
}

const TrainingSettings = React.lazy(() => import("./settings/TrainingSettings.jsx"));

export function SettingsPage() {
  const { settingsSection } = useOperator();
  const { hash } = useLocation();
  useEffect(() => {
    if (hash) {
      document.getElementById(hash.slice(1))?.scrollIntoView();
    }
  }, [hash]);
  return (
    <section className="panel page-panel" aria-labelledby="settings-title">
      <div className="panel-header">
        <div>
          <div className="section-label">Settings</div>
          <h2 id="settings-title">Settings</h2>
        </div>
      </div>
      <SettingsSections />
      {settingsSection === "training" ? (
        <React.Suspense fallback={<p role="status">Loading training settings…</p>}>
          <TrainingSettings />
        </React.Suspense>
      ) : (
        <>
          <EmailNotifications fetchJson={fetchJson} />
          <HuggingFaceToken />
        </>
      )}
    </section>
  );
}
