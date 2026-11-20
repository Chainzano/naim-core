import { useState } from "react";
import { fetchJson } from "../app/api.js";
import { useFeedback } from "../app/feedback.jsx";
import { useOperator } from "../app/OperatorContext.jsx";

// Admin actions for one hostd node: revoke, key rotation and new onboarding.
export function NodeAccessActions({ nodeName }) {
  const { authState, refreshAll, selectedPlane } = useOperator();
  const { act, confirm, prompt } = useFeedback();
  const [busy, setBusy] = useState("");
  const [onboardingKey, setOnboardingKey] = useState("");
  if (authState.user?.role !== "admin" || !nodeName) {
    return null;
  }

  async function post(action, body) {
    setBusy(action);
    try {
      return await act(async () => {
        const payload = await fetchJson(`/api/v1/hostd/hosts/${encodeURIComponent(nodeName)}/${action}`, {
          method: "POST",
          body: JSON.stringify(body),
        });
        await refreshAll(selectedPlane);
        return payload;
      });
    } finally {
      setBusy("");
    }
  }

  async function revoke() {
    const confirmed = await confirm({
      title: `Revoke node ${nodeName}`,
      message: "The node loses its controller session and cannot receive assignments until it is onboarded again.",
      confirmLabel: "Revoke node",
      danger: true,
    });
    if (confirmed) {
      await post("revoke", {});
    }
  }

  async function rotateKey() {
    const publicKey = await prompt({
      title: `Rotate key of node ${nodeName}`,
      message: "Paste the new public key that hostd on this node generated.",
      label: "Public key (base64)",
    });
    if (publicKey) {
      await post("rotate-key", { public_key_base64: publicKey.trim() });
    }
  }

  async function resetOnboarding() {
    const confirmed = await confirm({
      title: `Reset onboarding of node ${nodeName}`,
      message: "NAIM makes a new one-time onboarding key. The node must register again with this key.",
      confirmLabel: "Reset onboarding",
    });
    if (!confirmed) {
      return;
    }
    const payload = await post("reset-onboarding", {});
    setOnboardingKey(payload?.onboarding_key || "");
  }

  return (
    <section className="subpanel node-access-actions" aria-labelledby={`node-access-${nodeName}`}>
      <div className="subpanel-header">
        <h3 id={`node-access-${nodeName}`}>Node access</h3>
        <span className="subpanel-meta">Controller trust for this node</span>
      </div>
      <div className="toolbar">
        <button className="ghost-button" type="button" disabled={busy !== ""} onClick={rotateKey}>
          Rotate key
        </button>
        <button className="ghost-button" type="button" disabled={busy !== ""} onClick={resetOnboarding}>
          Reset onboarding
        </button>
        <button className="ghost-button danger-button" type="button" disabled={busy !== ""} onClick={revoke}>
          Revoke node
        </button>
      </div>
      {onboardingKey ? (
        <div className="success-banner" role="status">
          <span>New onboarding key. It is shown only once:</span>
          <code className="one-time-secret">{onboardingKey}</code>
        </div>
      ) : null}
    </section>
  );
}
