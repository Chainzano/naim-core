import { useEffect, useRef, useState } from "react";
import { fetchJson } from "../app/api.js";
import { LOGIN_LINKS_API, loginLinkFailureMessage, loginLinkTokenFromHash } from "../app/loginLinks.js";
import { publicPath } from "../publicPath.js";

// Opens a login link: the token goes from the URL fragment to the controller,
// and the controller sets the session cookie. Then the app loads again.
export function LoginLinkPage() {
  const tokenRef = useRef(null);
  if (tokenRef.current === null) {
    tokenRef.current = loginLinkTokenFromHash(window.location.hash);
  }
  const startedRef = useRef(false);
  const [error, setError] = useState("");

  useEffect(() => {
    // One request only: a second request would use the link again.
    if (startedRef.current) {
      return;
    }
    startedRef.current = true;
    // The token leaves the address bar and the history at once.
    window.history.replaceState(window.history.state, "", window.location.pathname);
    const token = tokenRef.current;
    if (!token) {
      setError(loginLinkFailureMessage({ status: 403 }));
      return;
    }
    fetchJson(`${LOGIN_LINKS_API}/redeem`, {
      method: "POST",
      body: JSON.stringify({ token }),
    })
      .then(() => window.location.replace(publicPath("/")))
      .catch((failure) => setError(loginLinkFailureMessage(failure)));
  }, []);

  return (
    <div className="app-shell auth-shell">
      <div className="starfield" aria-hidden="true" />
      <main className="auth-layout">
        <section className="panel auth-panel" aria-labelledby="login-link-title">
          <div className="auth-brand">
            <img className="brand-mark" src={publicPath("/favicon.svg")} alt="" />
            <span>NAIM</span>
          </div>
          <div className="panel-header">
            <div>
              <div className="section-label">Login link</div>
              <h2 id="login-link-title">{error ? "The login link did not work" : "Signing in"}</h2>
            </div>
          </div>
          {error ? (
            <>
              <div className="error-banner" role="alert">{error}</div>
              <div className="toolbar">
                <a className="ghost-button" href={publicPath("/")}>Go to the sign-in page</a>
              </div>
            </>
          ) : (
            <div className="page-copy" role="status">Checking the login link…</div>
          )}
        </section>
      </main>
    </div>
  );
}
