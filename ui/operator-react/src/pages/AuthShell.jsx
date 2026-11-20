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
    setAuthForm,
    setAuthMode,
  } = useOperator();
  const isBootstrap = authMode === "bootstrap";
  const isRegister = authMode === "register";
  const title = isBootstrap
    ? "Create the first admin"
    : isRegister
      ? "Complete invite registration"
      : "Sign in with a passkey";
  const detail = isBootstrap
    ? "The controller has no users yet. Create the initial admin and register a WebAuthn credential."
    : isRegister
      ? "Finish account activation from a one-time invite link. Password is stored only for enrollment; future login uses WebAuthn."
      : "Enter your username and continue with WebAuthn authentication.";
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
          {authError ? <div className="error-banner">{authError}</div> : null}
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
            {isBootstrap || isRegister ? (
              <>
                <label className="field-label" htmlFor="auth-password">Password</label>
                <input
                  id="auth-password"
                  className="text-input"
                  type="password"
                  value={authForm.password}
                  onChange={(event) =>
                    setAuthForm((current) => ({ ...current, password: event.target.value }))
                  }
                  autoComplete="new-password"
                />
              </>
            ) : null}
            <div className="toolbar">
              <button className="ghost-button" type="submit" disabled={authBusy}>
                {authBusy ? "Working..." : isBootstrap ? "Create admin" : isRegister ? "Register user" : "Continue"}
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
