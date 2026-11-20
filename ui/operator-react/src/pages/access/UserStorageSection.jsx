import { formatTimestamp } from "../../app/format.js";
import { useOperator } from "../../app/OperatorContext.jsx";
import { EmptyState } from "../../components/common.jsx";

export function UserStorageSection() {
  const {
    accessBusy,
    accessError,
    authState,
    handleAddUserStorageUser,
    handleDeleteUserStorageUser,
    refreshAccessData,
    setUserStorage,
    setUserStorageForm,
    userStorage,
    userStorageForm,
  } = useOperator();
  const userStorageNeedle = String(userStorage.search || "").trim().toLowerCase();
  const filteredUserStorageItems = (Array.isArray(userStorage.items) ? userStorage.items : [])
    .filter((item) => {
      if (!userStorageNeedle) {
        return true;
      }
      return [
        item?.id,
        item?.name,
        item?.public_key,
        item?.fingerprint,
        item?.last_authorized_at,
        item?.created_at,
        item?.updated_at,
      ]
        .map((value) => String(value || "").toLowerCase())
        .join(" ")
        .includes(userStorageNeedle);
    });

  return (
    <section className="panel page-panel" id="access-secured-users">
      <div className="panel-header">
        <div>
          <div className="section-label">User Storage</div>
          <h2>SSH identities</h2>
        </div>
        <div className="toolbar">
          <button
            className="ghost-button"
            type="button"
            disabled={accessBusy !== ""}
            onClick={() => refreshAccessData()}
          >
            Refresh users
          </button>
        </div>
      </div>
      {accessError ? <div className="error-banner">{accessError}</div> : null}
      {authState.user?.role === "admin" ? (
        <div className="panel-grid">
          <section className="subpanel">
            <div className="subpanel-header">
              <h3>Add identity</h3>
              <span className="subpanel-meta">SSH identities allowed by Secured Connection</span>
            </div>
            <form className="list-card access-form-card" onSubmit={handleAddUserStorageUser}>
              <label className="field-label" htmlFor="user-storage-name">Name</label>
              <input
                id="user-storage-name"
                className="text-input"
                type="text"
                value={userStorageForm.name}
                onChange={(event) =>
                  setUserStorageForm((current) => ({ ...current, name: event.target.value }))
                }
                placeholder="trading-terminal"
              />
              <label className="field-label" htmlFor="user-storage-public">Public key</label>
              <textarea
                id="user-storage-public"
                className="editor-textarea"
                value={userStorageForm.publicKey}
                onChange={(event) =>
                  setUserStorageForm((current) => ({ ...current, publicKey: event.target.value }))
                }
                placeholder="ssh-ed25519 AAAA..."
              />
              <div className="toolbar">
                <button
                  className="ghost-button"
                  type="submit"
                  disabled={
                    accessBusy !== "" ||
                    !userStorageForm.name.trim() ||
                    !userStorageForm.publicKey.trim()
                  }
                >
                  Add user
                </button>
              </div>
            </form>
          </section>

          <section className="subpanel">
            <div className="subpanel-header">
              <h3>Directory</h3>
              <span className="subpanel-meta">{filteredUserStorageItems.length} matching identities</span>
            </div>
            <label className="field-label">
              <span className="field-label-title">Filter users</span>
              <input
                className="text-input"
                value={userStorage.search}
                onChange={(event) =>
                  setUserStorage((current) => ({ ...current, search: event.target.value }))
                }
                placeholder="Search name, key, fingerprint, or last auth"
              />
            </label>
            <div className="list-column">
              {filteredUserStorageItems.length === 0 ? (
                <EmptyState title="No User Storage users" detail="Add a public SSH key to allow selection in Secured Connection." />
              ) : (
                filteredUserStorageItems.map((item) => (
                  <article className="list-card" key={item.id}>
                    <div className="card-row">
                      <strong>{item.name || "User Storage user"}</strong>
                      <span className="tag">{item.fingerprint}</span>
                    </div>
                    <div className="list-detail">
                      <div>{item.public_key}</div>
                      <div>last auth {formatTimestamp(item.last_authorized_at)}</div>
                    </div>
                    <div className="toolbar">
                      <button
                        className="ghost-button compact-button danger-button"
                        type="button"
                        disabled={accessBusy !== ""}
                        onClick={() => handleDeleteUserStorageUser(item.id)}
                      >
                        Revoke
                      </button>
                    </div>
                  </article>
                ))
              )}
            </div>
          </section>

          <section className="subpanel">
            <div className="subpanel-header">
              <h3>Authorization log</h3>
              <span className="subpanel-meta">Recent secured connection attempts</span>
            </div>
            <div className="list-column">
              {(Array.isArray(userStorage.authLog) ? userStorage.authLog : []).slice(0, 10).map((entry) => (
                <article className="list-card" key={entry.id}>
                  <div className="card-row">
                    <strong>{entry.event_type} / {entry.outcome}</strong>
                    <span className="tag">{entry.plane_name || "no-plane"}</span>
                  </div>
                  <div className="list-detail">
                    <div>{entry.user_name || entry.user_id || "unknown-user"}</div>
                    <div>{formatTimestamp(entry.created_at)} {entry.message ? `- ${entry.message}` : ""}</div>
                  </div>
                </article>
              ))}
              {(Array.isArray(userStorage.authLog) ? userStorage.authLog : []).length === 0 ? (
                <EmptyState title="No auth log entries" detail="Secured Connection authorization events will appear here." />
              ) : null}
            </div>
          </section>
        </div>
      ) : (
        <EmptyState title="Admin access required" detail="User Storage is available to controller admins only." />
      )}
    </section>
  );
}
