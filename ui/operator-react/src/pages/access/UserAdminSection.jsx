import { useEffect, useState } from "react";
import { fetchJson } from "../../app/api.js";
import { useFeedback } from "../../app/feedback.jsx";
import { useOperator } from "../../app/OperatorContext.jsx";
import { EmptyState } from "../../components/common.jsx";
import { pageUrl } from "../../publicPath.js";
import {
  USER_ROLES,
  formatUtcTimestamp,
  inviteKindLabel,
  inviteState,
  roleLabel,
  shortId,
  userAdminErrorMessage,
  usersPath,
} from "./userAdmin.js";

const INVITE_STATE_TAG = {
  active: "is-healthy",
  used: "",
  expired: "is-warning",
  revoked: "is-critical",
};

// The controller makes the link when it has the public address of the Web UI.
function registrationUrl(invite) {
  return invite.registration_url || pageUrl(`/register/${invite.token}`);
}

// The controller keeps only the hash of an invite token. The link is in the create
// response only, so this panel is the one place where the operator can copy it.
function OneTimeLink({ link, onHide }) {
  const [copyState, setCopyState] = useState("");
  async function copy() {
    try {
      await navigator.clipboard.writeText(link.url);
      setCopyState("Link copied.");
    } catch (_) {
      setCopyState("The browser did not copy the link. Select the link and copy it.");
    }
  }
  return (
    <div className="access-one-time-link" role="status">
      <strong>
        {link.kind === "recovery" ? `Recovery link for ${link.username}` : "Registration link"}
      </strong>
      <p>
        Copy this link now. It is not shown again. The link is valid for one registration
        until {formatUtcTimestamp(link.expiresAt)}.
      </p>
      <code tabIndex={0}>{link.url}</code>
      <div className="toolbar">
        <button className="primary-button" type="button" onClick={copy}>Copy link</button>
        <button className="ghost-button" type="button" onClick={onHide}>Hide link</button>
        {copyState ? <span className="list-detail">{copyState}</span> : null}
      </div>
    </div>
  );
}

function InviteCard({ invite, users, busy, onRevoke }) {
  const state = inviteState(invite);
  const target = users.find((user) => user.id === invite.target_user_id);
  return (
    <article className="list-card">
      <div className="card-row">
        <strong>{inviteKindLabel(invite.kind)} invite #{invite.id}</strong>
        <span className={`tag ${INVITE_STATE_TAG[state]}`}>{state}</span>
      </div>
      <div className="list-detail">
        {invite.kind === "recovery" ? (
          <div>for {target?.username || `user #${invite.target_user_id}`}</div>
        ) : null}
        <div>expires {formatUtcTimestamp(invite.expires_at)}</div>
        {invite.used_at ? <div>used {formatUtcTimestamp(invite.used_at)}</div> : null}
        {invite.revoked_at ? <div>revoked {formatUtcTimestamp(invite.revoked_at)}</div> : null}
      </div>
      {state === "active" ? (
        <div className="toolbar">
          <button
            className="ghost-button compact-button danger-button"
            type="button"
            disabled={busy}
            aria-label={`Revoke invite #${invite.id}`}
            onClick={() => onRevoke(invite)}
          >
            Revoke
          </button>
        </div>
      ) : null}
    </article>
  );
}

function UserCard({ user, isSelf, selected, busy, onRole, onToggleDisabled, onSelect }) {
  const roleId = `access-user-role-${user.id}`;
  return (
    <article className={`list-card user-admin-card${selected ? " is-selected" : ""}`}>
      <div className="card-row">
        <strong>{user.username}{isSelf ? " (you)" : ""}</strong>
        <span className={`tag ${user.disabled ? "is-critical" : "is-healthy"}`}>
          {user.disabled ? "Disabled" : "Active"}
        </span>
      </div>
      <dl className="user-admin-facts">
        <div><dt>Passkeys</dt><dd>{user.passkey_count ?? 0}</dd></div>
        <div><dt>Sessions</dt><dd>{user.active_session_count ?? 0}</dd></div>
        <div><dt>Last login</dt><dd>{formatUtcTimestamp(user.last_login_at)}</dd></div>
      </dl>
      <div className="toolbar user-admin-actions">
        <label className="field-label-inline" htmlFor={roleId}>
          <span className="sr-only">Role of {user.username}</span>
          <select
            id={roleId}
            className="text-input"
            value={user.role}
            disabled={busy}
            onChange={(event) => onRole(user, event.target.value)}
          >
            {USER_ROLES.map((role) => (
              <option key={role.value} value={role.value}>{role.label}</option>
            ))}
          </select>
        </label>
        <button
          className={`ghost-button compact-button${user.disabled ? "" : " danger-button"}`}
          type="button"
          disabled={busy}
          aria-label={`${user.disabled ? "Enable" : "Disable"} ${user.username}`}
          onClick={() => onToggleDisabled(user)}
        >
          {user.disabled ? "Enable" : "Disable"}
        </button>
        <button
          className="ghost-button compact-button"
          type="button"
          aria-expanded={selected}
          aria-controls={selected ? "access-user-detail" : undefined}
          aria-label={`Sessions and passkeys of ${user.username}`}
          onClick={() => onSelect(selected ? null : user.id)}
        >
          Sessions and passkeys
        </button>
      </div>
    </article>
  );
}

function UserDetail({ user, detail, busy, onRevokeSession, onRevokeAll, onRemovePasskey, onRecovery, onClose }) {
  return (
    <section className="subpanel" id="access-user-detail" aria-labelledby="access-user-detail-title">
      <div className="subpanel-header">
        <h3 id="access-user-detail-title">Sessions and passkeys: {user.username}</h3>
        <span className="subpanel-meta">{roleLabel(user.role)}</span>
      </div>
      <div className="toolbar">
        <button
          className="ghost-button"
          type="button"
          disabled={busy || user.disabled}
          title={user.disabled ? "Enable the user before you create a recovery link." : undefined}
          onClick={() => onRecovery(user)}
        >
          Create recovery link
        </button>
        <button
          className="ghost-button danger-button"
          type="button"
          disabled={busy || detail.sessions.length === 0}
          onClick={() => onRevokeAll(user)}
        >
          Revoke all sessions
        </button>
        <button className="ghost-button" type="button" onClick={onClose}>Close details</button>
      </div>
      {detail.loading ? <div className="list-detail" role="status">Loading sessions and passkeys…</div> : null}
      <div className="panel-grid user-admin-detail-grid">
        <div className="list-column" aria-label={`Sessions of ${user.username}`} role="group">
          <h4>Sessions</h4>
          {detail.sessions.length === 0 ? (
            <EmptyState title="No active sessions" detail="The user is not signed in." />
          ) : (
            detail.sessions.map((session) => (
              <article className="list-card" key={session.id}>
                <div className="card-row">
                  <strong>{session.session_kind} session</strong>
                  <span className="tag" title={session.id}>{shortId(session.id)}</span>
                </div>
                <div className="list-detail">
                  {session.plane_name ? <div>plane {session.plane_name}</div> : null}
                  <div>created {formatUtcTimestamp(session.created_at)}</div>
                  <div>last used {formatUtcTimestamp(session.last_used_at)}</div>
                  <div>expires {formatUtcTimestamp(session.expires_at)}</div>
                </div>
                <div className="toolbar">
                  <button
                    className="ghost-button compact-button danger-button"
                    type="button"
                    disabled={busy}
                    aria-label={`Revoke session ${shortId(session.id)}`}
                    onClick={() => onRevokeSession(user, session)}
                  >
                    Revoke session
                  </button>
                </div>
              </article>
            ))
          )}
        </div>
        <div className="list-column" aria-label={`Passkeys of ${user.username}`} role="group">
          <h4>Passkeys</h4>
          {detail.passkeys.length === 0 ? (
            <EmptyState
              title="No passkeys"
              detail="The user cannot sign in. Create a recovery link to register a new passkey."
            />
          ) : (
            detail.passkeys.map((passkey) => (
              <article className="list-card" key={passkey.id}>
                <div className="card-row">
                  <strong>Passkey #{passkey.id}</strong>
                  <span className="tag" title={passkey.credential_id}>{shortId(passkey.credential_id)}</span>
                </div>
                <div className="list-detail">
                  <div>
                    transports {Array.isArray(passkey.transports) && passkey.transports.length
                      ? passkey.transports.join(", ")
                      : "n/a"}
                  </div>
                  <div>created {formatUtcTimestamp(passkey.created_at)}</div>
                  <div>last used {formatUtcTimestamp(passkey.last_used_at)}</div>
                </div>
                <div className="toolbar">
                  <button
                    className="ghost-button compact-button danger-button"
                    type="button"
                    disabled={busy}
                    aria-label={`Remove passkey #${passkey.id}`}
                    onClick={() => onRemovePasskey(user, passkey)}
                  >
                    Remove passkey
                  </button>
                </div>
              </article>
            ))
          )}
        </div>
      </div>
    </section>
  );
}

const EMPTY_DETAIL = { sessions: [], passkeys: [], loading: false };

export function UserAdminSection() {
  const { authState, handleUnauthorized, refreshAuthState } = useOperator();
  const { confirm } = useFeedback();
  const [users, setUsers] = useState([]);
  const [invites, setInvites] = useState([]);
  const [loaded, setLoaded] = useState(false);
  const [busy, setBusy] = useState("");
  const [error, setError] = useState("");
  const [message, setMessage] = useState("");
  const [oneTimeLink, setOneTimeLink] = useState(null);
  const [selectedUserId, setSelectedUserId] = useState(null);
  const [detail, setDetail] = useState(EMPTY_DETAIL);
  const selfId = authState.user?.id;
  const selectedUser = users.find((user) => user.id === selectedUserId) || null;

  // Runs one request. A 401 signs out; other errors stay in this section.
  async function run(key, action) {
    setBusy(key);
    setError("");
    setMessage("");
    try {
      return await action();
    } catch (requestError) {
      if (requestError?.status === 401) {
        handleUnauthorized();
      } else {
        setError(userAdminErrorMessage(requestError));
      }
      return undefined;
    } finally {
      setBusy("");
    }
  }

  async function loadLists() {
    const [usersPayload, invitesPayload] = await Promise.all([
      fetchJson(usersPath()),
      fetchJson("/api/v1/auth/invites"),
    ]);
    setUsers(Array.isArray(usersPayload.items) ? usersPayload.items : []);
    setInvites(Array.isArray(invitesPayload.items) ? invitesPayload.items : []);
    setLoaded(true);
  }

  async function loadDetail(userId) {
    setDetail((current) => ({ ...current, loading: true }));
    try {
      const [sessionsPayload, passkeysPayload] = await Promise.all([
        fetchJson(usersPath(userId, "sessions")),
        fetchJson(usersPath(userId, "passkeys")),
      ]);
      setDetail({
        sessions: Array.isArray(sessionsPayload.items) ? sessionsPayload.items : [],
        passkeys: Array.isArray(passkeysPayload.items) ? passkeysPayload.items : [],
        loading: false,
      });
    } catch (requestError) {
      setDetail(EMPTY_DETAIL);
      throw requestError;
    }
  }

  function refresh() {
    return run("refresh", async () => {
      await loadLists();
      if (selectedUserId !== null) {
        await loadDetail(selectedUserId);
      }
    });
  }

  useEffect(() => {
    refresh();
  }, []);

  function selectUser(userId) {
    setSelectedUserId(userId);
    setDetail(EMPTY_DETAIL);
    if (userId !== null) {
      run("detail", () => loadDetail(userId));
    }
  }

  async function updateUser(user, change, success) {
    await run(`user:${user.id}`, async () => {
      const payload = await fetchJson(usersPath(user.id), {
        method: "PATCH",
        body: JSON.stringify(change),
      });
      setUsers((current) => current.map((item) => (item.id === user.id ? payload.user : item)));
      setMessage(success);
      if (user.id === selfId) {
        // A new own role changes the pages and sections that the session can use.
        await refreshAuthState();
      }
      if (selectedUserId === user.id) {
        await loadDetail(user.id);
      }
    });
  }

  async function changeRole(user, role) {
    if (role === user.role) {
      return;
    }
    if (user.id === selfId && user.role === "admin") {
      const accepted = await confirm({
        title: "Remove your administrator role",
        message: "You lose access to user administration immediately.",
        confirmLabel: "Change my role",
        danger: true,
      });
      if (!accepted) {
        return;
      }
    }
    await updateUser(user, { role }, `${user.username} is now ${roleLabel(role)}.`);
  }

  async function toggleDisabled(user) {
    if (!user.disabled) {
      const accepted = await confirm({
        title: `Disable ${user.username}`,
        message:
          user.id === selfId
            ? "You are signed in as this user. Your sessions end and you are signed out."
            : "The browser and SSH sessions of the user end. The access keys and MCP keys of the user stop working. The user cannot sign in.",
        confirmLabel: "Disable user",
        danger: true,
      });
      if (!accepted) {
        return;
      }
    }
    await updateUser(
      user,
      { disabled: !user.disabled },
      user.disabled ? `${user.username} is enabled.` : `${user.username} is disabled.`,
    );
  }

  async function createInvite() {
    await run("create-invite", async () => {
      const payload = await fetchJson("/api/v1/auth/invites", { method: "POST" });
      setOneTimeLink({
        kind: "registration",
        url: registrationUrl(payload.invite),
        expiresAt: payload.invite.expires_at,
      });
      await loadLists();
    });
  }

  async function revokeInvite(invite) {
    const accepted = await confirm({
      title: `Revoke invite #${invite.id}`,
      message: "The link of this invite stops working.",
      confirmLabel: "Revoke invite",
      danger: true,
    });
    if (!accepted) {
      return;
    }
    await run(`invite:${invite.id}`, async () => {
      await fetchJson(`/api/v1/auth/invites/${encodeURIComponent(invite.id)}`, { method: "DELETE" });
      setMessage(`Invite #${invite.id} is revoked.`);
      await loadLists();
    });
  }

  async function createRecovery(user) {
    await run(`recovery:${user.id}`, async () => {
      const payload = await fetchJson(usersPath(user.id, "recovery-invite"), { method: "POST" });
      setOneTimeLink({
        kind: "recovery",
        username: user.username,
        url: registrationUrl(payload.invite),
        expiresAt: payload.invite.expires_at,
      });
      await loadLists();
    });
  }

  async function revokeSession(user, session) {
    await run(`session:${session.id}`, async () => {
      await fetchJson(usersPath(user.id, `sessions/${encodeURIComponent(session.id)}`), {
        method: "DELETE",
      });
      setMessage(`A ${session.session_kind} session of ${user.username} is revoked.`);
      await Promise.all([loadLists(), loadDetail(user.id)]);
    });
  }

  async function revokeAllSessions(user) {
    const accepted = await confirm({
      title: `Revoke all sessions of ${user.username}`,
      message:
        user.id === selfId
          ? "This includes your current session. You are signed out."
          : "The user must sign in again.",
      confirmLabel: "Revoke all sessions",
      danger: true,
    });
    if (!accepted) {
      return;
    }
    await run(`sessions:${user.id}`, async () => {
      const payload = await fetchJson(usersPath(user.id, "sessions"), { method: "DELETE" });
      setMessage(`${payload.revoked ?? 0} sessions of ${user.username} are revoked.`);
      await Promise.all([loadLists(), loadDetail(user.id)]);
    });
  }

  async function removePasskey(user, passkey) {
    const accepted = await confirm({
      title: `Remove passkey #${passkey.id}`,
      message: `${user.username} cannot sign in with this passkey after you remove it.`,
      confirmLabel: "Remove passkey",
      danger: true,
    });
    if (!accepted) {
      return;
    }
    await run(`passkey:${passkey.id}`, async () => {
      await fetchJson(usersPath(user.id, `passkeys/${encodeURIComponent(passkey.id)}`), {
        method: "DELETE",
      });
      setMessage(`Passkey #${passkey.id} of ${user.username} is removed.`);
      await Promise.all([loadLists(), loadDetail(user.id)]);
    });
  }

  const isBusy = busy !== "";
  return (
    <section className="panel page-panel" id="access-users" aria-labelledby="access-users-title">
      <div className="panel-header">
        <div>
          <div className="section-label">Administration</div>
          <h2 id="access-users-title">Users</h2>
        </div>
        <div className="toolbar">
          <button className="ghost-button" type="button" disabled={isBusy} onClick={refresh}>
            Refresh users
          </button>
          <button className="ghost-button" type="button" disabled={isBusy} onClick={createInvite}>
            Create registration link
          </button>
        </div>
      </div>
      {error ? <div className="error-banner" role="alert">{error}</div> : null}
      {message ? <div className="success-banner" role="status">{message}</div> : null}
      {oneTimeLink ? <OneTimeLink link={oneTimeLink} onHide={() => setOneTimeLink(null)} /> : null}
      <div className="panel-grid user-admin-grid">
        <section className="subpanel" aria-labelledby="access-accounts-title">
          <div className="subpanel-header">
            <h3 id="access-accounts-title">Accounts</h3>
            <span className="subpanel-meta">{users.length} users</span>
          </div>
          <div className="list-column">
            {users.length === 0 ? (
              <EmptyState
                title={loaded ? "No users" : "Users are not loaded"}
                detail={loaded ? "Create a registration link for a new user." : "Select Refresh users."}
              />
            ) : (
              users.map((user) => (
                <UserCard
                  key={user.id}
                  user={user}
                  isSelf={user.id === selfId}
                  selected={user.id === selectedUserId}
                  busy={isBusy}
                  onRole={changeRole}
                  onToggleDisabled={toggleDisabled}
                  onSelect={selectUser}
                />
              ))
            )}
          </div>
        </section>
        <section className="subpanel" aria-labelledby="access-invites-title">
          <div className="subpanel-header">
            <h3 id="access-invites-title">Invites</h3>
            <span className="subpanel-meta">A link is shown only when you create it</span>
          </div>
          <div className="list-column">
            {invites.length === 0 ? (
              <EmptyState title="No active invites" detail="Create a one-time link for a new user." />
            ) : (
              invites.map((invite) => (
                <InviteCard
                  key={invite.id}
                  invite={invite}
                  users={users}
                  busy={isBusy}
                  onRevoke={revokeInvite}
                />
              ))
            )}
          </div>
        </section>
      </div>
      {selectedUser ? (
        <UserDetail
          user={selectedUser}
          detail={detail}
          busy={isBusy}
          onRevokeSession={revokeSession}
          onRevokeAll={revokeAllSessions}
          onRemovePasskey={removePasskey}
          onRecovery={createRecovery}
          onClose={() => selectUser(null)}
        />
      ) : null}
    </section>
  );
}
