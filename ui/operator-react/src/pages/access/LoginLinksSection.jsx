import { useCallback, useEffect, useState } from "react";
import { fetchJson } from "../../app/api.js";
import { useFeedback } from "../../app/feedback.jsx";
import {
  LOGIN_LINKS_API,
  LOGIN_LINK_DEFAULT_HOURS,
  LOGIN_LINK_MAX_HOURS,
  LOGIN_LINK_MAX_USES,
  LOGIN_LINK_MIN_HOURS,
  LOGIN_LINK_PATH,
  LOGIN_LINK_STATUS,
  formatTimeLeft,
  loginLinkHoursError,
  loginLinkStatus,
  loginLinkUsesError,
} from "../../app/loginLinks.js";
import { EmptyState } from "../../components/common.jsx";
import { pageUrl } from "../../publicPath.js";
import { formatUtcTimestamp } from "./userAdmin.js";
import "./loginLinks.css";

const EMPTY_FORM = { hours: String(LOGIN_LINK_DEFAULT_HOURS), maxUses: "1", label: "" };

// The controller keeps only the hash of the token, so the link is shown once.
function CreatedLink({ created, onHide }) {
  const [copyState, setCopyState] = useState("");
  async function copy() {
    try {
      await navigator.clipboard.writeText(created.url);
      setCopyState("Link copied.");
    } catch (_) {
      setCopyState("The browser did not copy the link. Select the link and copy it.");
    }
  }
  return (
    <div className="access-one-time-link login-link-created" role="status">
      <strong>Login link to your account</strong>
      <p>
        Copy this link now. It is not shown again. A person who opens it is signed in to your
        account without a passkey, until {formatUtcTimestamp(created.expiresAt)}
        {created.maxUses > 1 ? `, for ${created.maxUses} sign-ins` : ", for one sign-in"}.
        Give it only to a person you trust.
      </p>
      <code tabIndex={0}>{created.url}</code>
      <div className="toolbar">
        <button className="primary-button" type="button" onClick={copy}>Copy link</button>
        <button className="ghost-button" type="button" onClick={onHide}>Hide link</button>
        {copyState ? <span className="list-detail">{copyState}</span> : null}
      </div>
    </div>
  );
}

function LinkCard({ link, busy, onRevoke }) {
  const status = loginLinkStatus(link);
  const view = LOGIN_LINK_STATUS[status];
  return (
    <article className="list-card login-link-card" data-testid="login-link-card">
      <div className="card-row">
        <strong>{link.label || `Login link #${link.id}`}</strong>
        <span className={`tag ${view.tag}`}>{view.label}</span>
      </div>
      <dl className="login-link-facts">
        <div><dt>Created</dt><dd>{formatUtcTimestamp(link.created_at)}</dd></div>
        <div>
          <dt>Expires</dt>
          <dd>{formatUtcTimestamp(link.expires_at)} <span className="list-detail">({formatTimeLeft(link.expires_at)})</span></dd>
        </div>
        <div><dt>Uses</dt><dd>{link.use_count} of {link.max_uses}</dd></div>
        <div>
          <dt>Last use</dt>
          <dd>
            {link.last_used_at
              ? `${formatUtcTimestamp(link.last_used_at)}${link.last_used_ip ? ` from ${link.last_used_ip}` : ""}`
              : "not used"}
          </dd>
        </div>
        <div><dt>Open sessions</dt><dd>{link.active_session_count}</dd></div>
      </dl>
      <div className="toolbar">
        <button
          className="ghost-button compact-button danger-button"
          type="button"
          disabled={busy}
          onClick={() => onRevoke(link)}
        >
          Revoke
        </button>
      </div>
    </article>
  );
}

export function LoginLinksSection() {
  const { act, confirm } = useFeedback();
  const [links, setLinks] = useState([]);
  const [loadError, setLoadError] = useState("");
  const [busy, setBusy] = useState(false);
  const [form, setForm] = useState(EMPTY_FORM);
  const [created, setCreated] = useState(null);

  const load = useCallback(async () => {
    try {
      const payload = await fetchJson(LOGIN_LINKS_API);
      setLinks(Array.isArray(payload.items) ? payload.items : []);
      setLoadError("");
    } catch (error) {
      setLoadError(error.message || String(error));
    }
  }, []);

  useEffect(() => {
    load();
  }, [load]);

  const hoursError = loginLinkHoursError(form.hours);
  const usesError = loginLinkUsesError(form.maxUses);

  async function create(event) {
    event.preventDefault();
    if (hoursError || usesError) {
      return;
    }
    setBusy(true);
    const payload = await act(() =>
      fetchJson(LOGIN_LINKS_API, {
        method: "POST",
        body: JSON.stringify({
          hours: Number(form.hours),
          max_uses: Number(form.maxUses),
          label: form.label.trim(),
        }),
      }),
    );
    if (payload) {
      setCreated({
        url: payload.login_url || pageUrl(`${LOGIN_LINK_PATH}#${payload.token}`),
        expiresAt: payload.link.expires_at,
        maxUses: payload.link.max_uses,
      });
      setForm(EMPTY_FORM);
      await load();
    }
    setBusy(false);
  }

  async function revoke(link) {
    const accepted = await confirm({
      title: `Revoke ${link.label || `login link #${link.id}`}`,
      message: "The link stops working. The sessions that were opened with it end at once.",
      confirmLabel: "Revoke link",
      danger: true,
    });
    if (!accepted) {
      return;
    }
    setBusy(true);
    const payload = await act(() =>
      fetchJson(`${LOGIN_LINKS_API}/${link.id}`, { method: "DELETE" }),
    );
    if (payload) {
      const ended = Number(payload.sessions_revoked) || 0;
      await act(load, {
        success: `The login link is revoked. ${ended === 1 ? "1 session ended" : `${ended} sessions ended`}.`,
      });
    }
    setBusy(false);
  }

  return (
    <section className="panel page-panel" id="access-login-links" aria-labelledby="access-login-links-title">
      <div className="panel-header">
        <div>
          <div className="section-label">Access</div>
          <h2 id="access-login-links-title">Login links</h2>
        </div>
        <div className="toolbar">
          <button className="ghost-button" type="button" disabled={busy} onClick={() => act(load)}>
            Refresh links
          </button>
        </div>
      </div>
      <div className="page-copy">
        A login link signs a person in to your account without a passkey. The session ends when
        the link expires or when you revoke the link. A login link session cannot manage login
        links, access keys, passkeys, SSH keys or users.
      </div>
      {loadError ? <div className="error-banner" role="alert">{loadError}</div> : null}
      <div className="panel-grid">
        <section className="subpanel">
          <div className="subpanel-header">
            <h3>New link</h3>
            <span className="subpanel-meta">Only for your own account</span>
          </div>
          <form className="list-card access-form-card login-link-form" onSubmit={create} noValidate>
            <label className="field-label" htmlFor="login-link-hours">Valid for (hours)</label>
            <input
              id="login-link-hours"
              className="text-input"
              type="number"
              inputMode="numeric"
              min={LOGIN_LINK_MIN_HOURS}
              max={LOGIN_LINK_MAX_HOURS}
              step="1"
              value={form.hours}
              aria-invalid={hoursError ? "true" : "false"}
              aria-describedby="login-link-hours-hint"
              onChange={(event) => setForm((current) => ({ ...current, hours: event.target.value }))}
            />
            <span id="login-link-hours-hint" className={`field-hint ${hoursError ? "is-warning" : ""}`}>
              {hoursError || `From ${LOGIN_LINK_MIN_HOURS} to ${LOGIN_LINK_MAX_HOURS} hours (7 days).`}
            </span>
            <label className="field-label" htmlFor="login-link-uses">Sign-ins</label>
            <input
              id="login-link-uses"
              className="text-input"
              type="number"
              inputMode="numeric"
              min="1"
              max={LOGIN_LINK_MAX_USES}
              step="1"
              value={form.maxUses}
              aria-invalid={usesError ? "true" : "false"}
              aria-describedby="login-link-uses-hint"
              onChange={(event) => setForm((current) => ({ ...current, maxUses: event.target.value }))}
            />
            <span id="login-link-uses-hint" className={`field-hint ${usesError ? "is-warning" : ""}`}>
              {usesError || "How many times the link can sign a person in. One is the safest."}
            </span>
            <label className="field-label" htmlFor="login-link-label">Note (optional)</label>
            <input
              id="login-link-label"
              className="text-input"
              type="text"
              maxLength={80}
              value={form.label}
              placeholder="For example: support visit"
              onChange={(event) => setForm((current) => ({ ...current, label: event.target.value }))}
            />
            <div className="toolbar">
              <button
                className="primary-button"
                type="submit"
                disabled={busy || Boolean(hoursError || usesError)}
              >
                Create login link
              </button>
            </div>
          </form>
          {created ? <CreatedLink created={created} onHide={() => setCreated(null)} /> : null}
        </section>
        <section className="subpanel">
          <div className="subpanel-header">
            <h3>Active links</h3>
            <span className="subpanel-meta">{links.length} not expired or revoked</span>
          </div>
          <div className="list-column">
            {links.length === 0 ? (
              <EmptyState title="No login links" detail="The links that you make show here until they expire or you revoke them." />
            ) : (
              links.map((link) => (
                <LinkCard key={link.id} link={link} busy={busy} onRevoke={revoke} />
              ))
            )}
          </div>
        </section>
      </div>
    </section>
  );
}
