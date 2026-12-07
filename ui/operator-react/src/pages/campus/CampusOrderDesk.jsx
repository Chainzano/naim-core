import { useEffect, useState } from "react";
import { fetchJson } from "../../app/api.js";
import { officeApiPath } from "../../office.js";

// The order desk gives a goal to the office of the selected plane.
export function CampusOrderDesk({ plane }) {
  const [text, setText] = useState("");
  const [busy, setBusy] = useState(false);
  const [message, setMessage] = useState({ text: "", error: false });
  const target = plane?.office ? plane.name : "";

  useEffect(() => {
    setMessage({ text: "", error: false });
  }, [target]);

  const submit = async (event) => {
    event.preventDefault();
    const goal = text.trim();
    if (!target || !goal) return;
    setBusy(true);
    try {
      await fetchJson(officeApiPath(target, "goals"), { method: "POST", body: JSON.stringify({ text: goal, origin: "operator" }) });
      setText("");
      setMessage({ text: `The goal went to the office of ${target}.`, error: false });
    } catch (failure) {
      setMessage({ text: failure?.message || "The office refused the goal.", error: true });
    } finally {
      setBusy(false);
    }
  };

  return (
    <form className="campus-order-desk" onSubmit={submit} aria-label="Order desk">
      <div className="campus-order-target">
        <span className="section-label">Goal for</span>
        <strong>{target || (plane ? `${plane.name} has no office` : "select a plane with an office")}</strong>
      </div>
      <label className="sr-only" htmlFor="campus-goal-text">Goal text</label>
      <input
        id="campus-goal-text"
        value={text}
        disabled={!target || busy}
        placeholder="Give a goal, for example: find the risks of the night and plan safe actions"
        onChange={(event) => setText(event.target.value)}
      />
      <button type="submit" className="primary-button" disabled={!target || !text.trim() || busy}>
        {busy ? "Sending…" : "Give goal"}
      </button>
      {message.text ? (
        <p className={`campus-order-message ${message.error ? "is-error" : ""}`} role={message.error ? "alert" : "status"}>{message.text}</p>
      ) : null}
    </form>
  );
}
