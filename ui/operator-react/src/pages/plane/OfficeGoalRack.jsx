import { Suspense, lazy, useEffect, useRef, useState } from "react";
import { cardTime, goalCard } from "../../office.js";

// The Markdown renderer loads only when a goal has an answer.
const GoalResult = lazy(() => import("./GoalResult.jsx"));

const ACTIVE_GOAL_STATES = new Set(["planning", "running", "waiting_approval", "merging", "needs_input"]);

function stateLabel(state) {
  return String(state || "unknown").replace(/_/g, " ");
}

function count(value) {
  const number = Number(value);
  return Number.isFinite(number) ? number.toLocaleString("en-GB") : "—";
}

// The time-card rack: one card for each goal with its punch time, title, and
// short summary. A click on a card opens the full goal.
export default function OfficeGoalRack({ goals, busy, onCancel }) {
  const [openId, setOpenId] = useState("");
  const open = openId ? goals.find((goal) => goal.id === openId) : null;

  return (
    <>
      <ul className="office-cards">
        {goals.map((goal) => {
          const card = goalCard(goal);
          const time = cardTime(goal.created_at);
          return (
            <li key={goal.id} className={`office-card is-${goal.state}`}>
              <button className="office-card-button" type="button" aria-haspopup="dialog" onClick={() => setOpenId(goal.id)}>
                <span className="office-card-band">
                  <time dateTime={time.iso} title={time.full}>{time.time}</time>
                  <small>{time.day}</small>
                </span>
                <span className="office-card-body">
                  <span className="office-item-head">
                    <strong className="office-card-title">{card.title}</strong>
                    <span className={`office-tag is-${goal.state}`}>{stateLabel(goal.state)}</span>
                  </span>
                  {card.summary ? <span className="office-card-summary">{card.summary}</span> : null}
                  {card.writing ? <span className="office-card-summary is-writing">The office writes a short summary…</span> : null}
                </span>
              </button>
            </li>
          );
        })}
      </ul>
      {open ? <GoalDialog goal={open} busy={busy} onCancel={onCancel} onClose={() => setOpenId("")} /> : null}
    </>
  );
}

function GoalDialog({ goal, busy, onCancel, onClose }) {
  const dialogRef = useRef(null);
  const card = goalCard(goal);
  const created = cardTime(goal.created_at);
  const updated = cardTime(goal.updated_at);
  const titleId = `office-goal-dialog-${goal.id}`;

  useEffect(() => {
    const dialog = dialogRef.current;
    if (dialog && !dialog.open) dialog.showModal();
    return () => {
      if (dialog?.open) dialog.close();
    };
  }, []);

  return (
    <dialog
      ref={dialogRef}
      className="modal-card office-goal-dialog"
      aria-labelledby={titleId}
      onCancel={(event) => {
        event.preventDefault();
        onClose();
      }}
      onClick={(event) => {
        if (event.target === event.currentTarget) onClose();
      }}
    >
      <div className="office-goal-dialog-body">
        <div className="office-item-head">
          <h2 id={titleId}>{card.title}</h2>
          <span className={`office-tag is-${goal.state}`}>{stateLabel(goal.state)}</span>
        </div>
        {card.summary ? <p className="office-goal-summary">{card.summary}</p> : null}
        {card.writing ? <p className="office-goal-summary is-writing">The office writes a short summary…</p> : null}
        <dl className="office-goal-facts">
          <dt>Goal</dt>
          <dd className="is-code">{goal.id}</dd>
          <dt>Given by</dt>
          <dd>{goal.origin || "—"}</dd>
          <dt>Given</dt>
          <dd><time dateTime={created.iso}>{created.full || "—"}</time></dd>
          <dt>Last change</dt>
          <dd><time dateTime={updated.iso}>{updated.full || "—"}</time></dd>
          <dt>Tasks done</dt>
          <dd>{`${count(goal.done_count ?? 0)} of ${count(goal.task_count ?? 0)}`}</dd>
          <dt>Rounds</dt>
          <dd>{count(goal.rounds ?? 0)}</dd>
          <dt>Failures</dt>
          <dd>{count(goal.failures ?? 0)}</dd>
          <dt>Tokens</dt>
          <dd>{count(goal.tokens ?? 0)}</dd>
        </dl>
        <h3>Goal text</h3>
        <pre className="office-goal-text">{goal.text}</pre>
        {goal.question ? (
          <>
            <h3>Question to you</h3>
            <p className="office-goal-question">{goal.question}</p>
          </>
        ) : null}
        {goal.result ? (
          <>
            <h3>Result</h3>
            <Suspense fallback={<p className="office-muted" role="status">Loading the result…</p>}>
              <GoalResult text={goal.result} />
            </Suspense>
          </>
        ) : null}
      </div>
      <div className="toolbar office-goal-dialog-actions">
        {ACTIVE_GOAL_STATES.has(goal.state) ? (
          <button className="ghost-button danger-button" type="button" disabled={busy !== ""} onClick={() => onCancel(goal)}>
            Cancel goal
          </button>
        ) : null}
        <button className="primary-button" type="button" onClick={onClose}>Close</button>
      </div>
    </dialog>
  );
}
