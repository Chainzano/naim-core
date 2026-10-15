import React, { useEffect, useState } from "react";

const root = "/api/v1/me/notifications/email";
const severityLabels = { info: "Information", warning: "Warning", error: "Error", critical: "Critical" };
export default function EmailNotifications({ fetchJson }) {
  const [settings, setSettings] = useState(null);
  const [saved, setSaved] = useState(null);
  const [catalog, setCatalog] = useState([]);
  const [history, setHistory] = useState([]);
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState("");
  const [message, setMessage] = useState("");
  const dirty = JSON.stringify(settings) !== JSON.stringify(saved);
  useEffect(() => {
    let active = true;
    Promise.all([fetchJson(root), fetchJson(`${root}/catalog`), fetchJson(`${root}/deliveries`)])
      .then(([value, types, deliveries]) => { if (!Array.isArray(value.severities) || !Array.isArray(value.event_types) || !Array.isArray(types.items) || !Array.isArray(deliveries.items)) throw new Error("Invalid email settings response"); if (active) { setSettings(value); setSaved(value); setCatalog(types.items); setHistory(deliveries.items); } })
      .catch(() => { if (active) setError("Could not load email settings. Try again."); });
    return () => { active = false; };
  }, [fetchJson]);
  const change = (key, value) => setSettings((current) => ({ ...current, [key]: value }));
  const toggleList = (key, value, checked) => change(key, checked ? [...new Set([...settings[key], value])] : settings[key].filter((item) => item !== value));
  async function act(test = false) {
    setBusy(true); setError(""); setMessage("");
    try {
      if (test) { await fetchJson(`${root}/test`, { method: "POST", body: JSON.stringify({}) }); setMessage("Test queued. Normal delivery settings have not changed."); }
      else {
        const { email, event_types, severities, recoveries } = settings;
        const input = { email: email.trim(), event_types, severities, recoveries };
        if (saved.configured) input.enabled = settings.enabled;
        const value = await fetchJson(root, { method: "PUT", body: JSON.stringify(input) });
        setSaved(value); setSettings(value); setMessage("Email settings saved.");
      }
      setHistory((await fetchJson(`${root}/deliveries`)).items);
    } catch { setError("Could not complete this request. Check the address and selected events, then try again."); }
    finally { setBusy(false); }
  }
  return <section className="subpanel email-notifications" aria-labelledby="email-heading">
    <div className="subpanel-header"><h3 id="email-heading">Email notifications</h3><span className="subpanel-meta">Your personal subscription</span></div>
    {error && <div className="error-banner" role="alert">{error}</div>}
    {message && <p role="status">{message}</p>}
    {!settings ? <p>Loading email settings…</p> : <>
      <p className="subpanel-meta">Service Notifications sends concise English messages. Only new events are sent.</p>
      <p className="subpanel-meta">Training runs can also subscribe to completion and action-required messages. They use this address and respect the main email switch.</p>
      {!settings.transport_ready && <p role="status">Email delivery is not configured on this server.</p>}
      <form className="list-card access-form-card" onSubmit={(event) => { event.preventDefault(); void act(); }}>
        <label className="field-label" htmlFor="notification-email">Recipient email</label>
        <input id="notification-email" className="text-input" type="email" maxLength={254} autoComplete="email" required value={settings.email} onChange={(event) => change("email", event.target.value)} />
        {settings.configured ? <label className="email-choice"><input type="checkbox" checked={settings.enabled} onChange={(event) => change("enabled", event.target.checked)} /> Send email notifications</label> : <p className="subpanel-meta">Notifications turn on when you first save an address.</p>}
        <fieldset><legend>Severity</legend><div className="toolbar">{Object.entries(severityLabels).map(([value, label]) => <label className="email-choice" key={value}><input type="checkbox" checked={settings.severities.includes(value)} onChange={(event) => toggleList("severities", value, event.target.checked)} />{label}</label>)}</div></fieldset>
        <label className="email-choice"><input type="checkbox" checked={settings.recoveries} onChange={(event) => change("recoveries", event.target.checked)} /> Include recovery after a reported problem</label>
        <fieldset><legend>Event types</legend>
          <label className="email-choice"><input type="checkbox" checked={settings.event_types.includes("*")} onChange={(event) => change("event_types", event.target.checked ? ["*"] : [])} /> All event types, including new types</label>
          {!settings.event_types.includes("*") && <div className="email-event-list">{catalog.map((item) => <label className="email-choice" key={item.id}><input type="checkbox" checked={settings.event_types.includes(item.id)} onChange={(event) => toggleList("event_types", item.id, event.target.checked)} />{item.category}: {item.type}</label>)}{!catalog.length && <p>No event types have been recorded yet.</p>}</div>}
        </fieldset>
        <div className="toolbar"><button className="primary-button" disabled={busy || !dirty} type="submit">{busy ? "Please wait…" : "Save email settings"}</button><button className="ghost-button" disabled={busy || dirty || !saved.email || !settings.transport_ready} type="button" onClick={() => void act(true)}>Send test email</button></div>
        {dirty && <p className="subpanel-meta">Save changes before sending a test.</p>}
      </form>
      <div className="subpanel-header"><h4>Recent deliveries</h4><button className="ghost-button" type="button" onClick={() => fetchJson(`${root}/deliveries`).then((value) => setHistory(value.items)).catch(() => setError("Could not refresh delivery history."))}>Refresh deliveries</button></div>
      {!history.length ? <p>No email deliveries yet.</p> : <ul className="list-column">{history.map((item) => <li className="list-card" key={item.id}><strong>{item.title}</strong><div>{item.status.replaceAll("_", " ")} · {new Date(item.created_unix * 1000).toLocaleString(undefined, { hourCycle: "h23" })} · Attempts: {item.attempts}</div>{item.last_error && <p>Delivery needs attention. Check server email settings.</p>}</li>)}</ul>}
    </>}
  </section>;
}
