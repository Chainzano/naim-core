import { fetchJson } from "../app/api.js";
import { formatTimestamp } from "../app/format.js";
import { useOperator } from "../app/OperatorContext.jsx";
import { EmptyState } from "../components/common.jsx";
import McpSettings from "../McpSettings.jsx";
import { LoginLinksSection } from "./access/LoginLinksSection.jsx";
import { UserAdminSection } from "./access/UserAdminSection.jsx";
import { UserStorageSection } from "./access/UserStorageSection.jsx";

function ProfileSection() {
  const {
    accessBusy,
    accessError,
    authState,
    handleAddSshKey,
    handleDeleteSshKey,
    handleLogout,
    refreshAccessData,
    setSshKeyForm,
    sshKeyForm,
    sshKeys,
  } = useOperator();
  // A login link session can read the SSH keys but cannot change them.
  const linkSession = Boolean(authState.loginLink);
  return (
    <section className="panel page-panel" id="access-profile" aria-labelledby="access-profile-title">
      <div className="panel-header">
        <div>
          <div className="section-label">Access</div>
          <h2 id="access-profile-title">User profile</h2>
        </div>
        <div className="toolbar">
          <button
            className="ghost-button"
            type="button"
            disabled={accessBusy !== ""}
            onClick={() => refreshAccessData()}
          >
            Refresh access
          </button>
          <button
            className="ghost-button danger-button"
            type="button"
            disabled={accessBusy !== ""}
            onClick={handleLogout}
          >
            Log out
          </button>
        </div>
      </div>
      {accessError ? <div className="error-banner">{accessError}</div> : null}
      <div className="panel-grid">
        <section className="subpanel">
          <div className="subpanel-header">
            <h3>Identity</h3>
            <span className="subpanel-meta">
              {linkSession ? "Login link session" : "Controller-owned WebAuthn session"}
            </span>
          </div>
          <div className="list-card">
            <div className="metric-grid compact-metric-grid">
              <div className="metric-row"><span>User</span><strong>{authState.user?.username || "n/a"}</strong></div>
              <div className="metric-row"><span>Role</span><strong>{authState.user?.role || "n/a"}</strong></div>
              <div className="metric-row"><span>Last login</span><strong>{formatTimestamp(authState.user?.last_login_at)}</strong></div>
            </div>
          </div>
        </section>

        <section className="subpanel">
          <div className="subpanel-header">
            <h3>SSH public keys</h3>
            <span className="subpanel-meta">Used for SSH challenge sign-in</span>
          </div>
          <form className="list-card access-form-card" onSubmit={handleAddSshKey}>
            <label className="field-label" htmlFor="ssh-key-label">Label</label>
            <input
              id="ssh-key-label"
              className="text-input"
              type="text"
              value={sshKeyForm.label}
              onChange={(event) =>
                setSshKeyForm((current) => ({ ...current, label: event.target.value }))
              }
              placeholder="Laptop"
            />
            <label className="field-label" htmlFor="ssh-key-public">Public key</label>
            <textarea
              id="ssh-key-public"
              className="editor-textarea"
              value={sshKeyForm.publicKey}
              onChange={(event) =>
                setSshKeyForm((current) => ({ ...current, publicKey: event.target.value }))
              }
              placeholder="ssh-ed25519 AAAA..."
            />
            <div className="toolbar">
              <button
                className="ghost-button"
                type="submit"
                disabled={accessBusy !== "" || linkSession || !sshKeyForm.publicKey.trim()}
              >
                Add SSH key
              </button>
              {linkSession ? (
                <span className="list-detail">A login link session cannot change SSH keys.</span>
              ) : null}
            </div>
          </form>
          <div className="list-column">
            {sshKeys.length === 0 ? (
              <EmptyState title="No SSH keys" detail="Attach a public key to enable SSH API authorization." />
            ) : (
              sshKeys.map((key) => (
                <article className="list-card" key={key.id}>
                  <div className="card-row">
                    <strong>{key.label || "SSH key"}</strong>
                    <span className="tag">{key.fingerprint}</span>
                  </div>
                  <div className="list-detail">
                    <div>{key.public_key}</div>
                    <div>created {formatTimestamp(key.created_at)}</div>
                  </div>
                  <div className="toolbar">
                    <button
                      className="ghost-button compact-button danger-button"
                      type="button"
                      disabled={accessBusy !== "" || linkSession}
                      onClick={() => handleDeleteSshKey(key.id)}
                    >
                      Remove
                    </button>
                  </div>
                </article>
              ))
            )}
          </div>
        </section>
      </div>
    </section>
  );
}

function AccessKeysSection() {
  return (
    <section className="panel page-panel" id="access-keys" aria-label="Access keys">
      <McpSettings fetchJson={fetchJson} />
    </section>
  );
}

// A login link session cannot manage credentials, keys or users, so the sections
// that only manage them stay hidden in such a session.
const notLinkSession = (_user, auth) => !auth?.loginLink;

// Sections of the Access page in display order. Add a section here to extend the
// page. `visible` gets the signed-in user and the auth state, and hides a section
// that the user cannot use.
export const ACCESS_SECTIONS = [
  { id: "access-profile", label: "Profile", Component: ProfileSection },
  {
    id: "access-login-links",
    label: "Login links",
    Component: LoginLinksSection,
    visible: notLinkSession,
  },
  { id: "access-keys", label: "Access keys", Component: AccessKeysSection, visible: notLinkSession },
  {
    id: "access-users",
    label: "Users",
    Component: UserAdminSection,
    visible: (user, auth) => user?.role === "admin" && notLinkSession(user, auth),
  },
  {
    id: "access-secured-users",
    label: "Secured Connection users",
    Component: UserStorageSection,
    visible: notLinkSession,
  },
];

export function AccessPage() {
  const { authState } = useOperator();
  const sections = ACCESS_SECTIONS.filter(
    (section) => !section.visible || section.visible(authState.user, authState),
  );
  return (
    <div className="page-stack">
      <nav className="page-tabs" aria-label="Access sections">
        {sections.map((section) => (
          <a key={section.id} className="tab-link" href={`#${section.id}`}>{section.label}</a>
        ))}
      </nav>
      {sections.map(({ id, Component }) => <Component key={id} />)}
    </div>
  );
}
