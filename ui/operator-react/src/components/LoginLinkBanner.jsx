import { useOperator } from "../app/OperatorContext.jsx";
import { formatUtcTimestamp } from "../pages/access/userAdmin.js";
import "../pages/access/loginLinks.css";

// Tells that the session came from a login link: whose account it is, until
// when, and what the session cannot change.
export function LoginLinkBanner() {
  const { accessBusy, authState, handleLogout } = useOperator();
  const link = authState.loginLink;
  if (!link) {
    return null;
  }
  return (
    <div className="login-link-banner" role="status" aria-label="Login link session">
      <div className="login-link-banner-text">
        <strong>
          Signed in by a login link of {link.owner}, until {formatUtcTimestamp(link.expires_at)}.
        </strong>
        <span>This session cannot manage login links, access keys, passkeys, SSH keys or users.</span>
      </div>
      <button
        className="ghost-button compact-button"
        type="button"
        disabled={accessBusy !== ""}
        onClick={handleLogout}
      >
        Sign out
      </button>
    </div>
  );
}
