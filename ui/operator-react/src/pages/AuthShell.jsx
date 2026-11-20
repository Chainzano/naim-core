import { useOperator } from "../app/OperatorContext.jsx";
import { publicPath } from "../publicPath.js";

export function AuthShell() {
  const {
    authBusy,
    authError,
    authForm,
    authMode,
    handleBootstrapSubmit,
    handleLoginSubmit,
    handleRegisterSubmit,
    initialInviteToken,
    inviteLookup,
    setAuthForm,
    setAuthMode,
  } = useOperator();
  const isBootstrap = authMode === "bootstrap";
  const isRegister = authMode === "register";
  const isRecovery = isRegister && inviteLookup?.kind === "recovery";
  const inviteInvalid = isRegister && inviteLookup?.valid === false;
  const title = isBootstrap
    ? "Create the first admin"
    : isRecovery
      ? "Recover account access"
      : isRegister
        ? "Complete invite registration"
        : "Sign in with a passkey";
  const detail = isBootstrap
    ? "The controller has no users yet. Create the first administrator and register a passkey."
    : isRecovery
      ? `Register a new passkey for the user ${inviteLookup.username}. The earlier passkeys stay until an administrator removes them.`
      : isRegister
        ? "Register a passkey with a one-time invite link. You sign in with this passkey."
        : "Enter your username and continue with your passkey.";
  return (
    <div className="app-shell auth-shell">
      <div className="starfield" aria-hidden="true" />
      <main className="auth-layout">
        <section className="panel auth-panel">
          <div className="auth-brand"><img className="brand-mark" src={publicPath("/favicon.svg")} alt="" /><span>NAIM</span></div>
          <div className="panel-header">
            <div>
              <div className="section-label">Protected Access</div>
              <h2>{title}</h2>
            </div>
          </div>
          <div className="page-copy">{detail}</div>
          {authError ? <div className="error-banner" role="alert">{authError}</div> : null}
          <form
            className="auth-form"
            onSubmit={
              isBootstrap
                ? handleBootstrapSubmit
                : isRegister
                  ? handleRegisterSubmit
                  : handleLoginSubmit
            }
          >
            {isRegister ? (
              <>
                <label className="field-label" htmlFor="invite-token">Invite token</label>
                <input
                  id="invite-token"
                  className="text-input"
                  type="text"
                  value={authForm.inviteToken}
                  onChange={(event) =>
                    setAuthForm((current) => ({ ...current, inviteToken: event.target.value }))
                  }
                  spellCheck="false"
                />
              </>
            ) : null}
            {inviteInvalid ? (
              <div className="error-banner" role="alert">
                The invite is missing, expired, revoked or already used. Ask an administrator for a new link.
              </div>
            ) : null}
            {isRecovery ? null : (
              <>
                <label className="field-label" htmlFor="auth-username">Username</label>
                <input
                  id="auth-username"
                  className="text-input"
                  type="text"
                  value={authForm.username}
                  onChange={(event) =>
                    setAuthForm((current) => ({ ...current, username: event.target.value }))
                  }
                  autoComplete="username webauthn"
                  spellCheck="false"
                />
              </>
            )}
            <div className="toolbar">
              <button className="ghost-button" type="submit" disabled={authBusy || inviteInvalid}>
                {authBusy
                  ? "Working..."
                  : isBootstrap
                    ? "Create admin"
                    : isRecovery
                      ? "Register passkey"
                      : isRegister
                        ? "Register user"
                        : "Continue"}
              </button>
              {!isBootstrap ? (
                <button
                  className="ghost-button"
                  type="button"
                  disabled={authBusy}
                  onClick={() => setAuthMode(initialInviteToken ? "register" : "login")}
                >
                  Reset
                </button>
              ) : null}
            </div>
          </form>
        </section>
      </main>
    </div>
  );
}
