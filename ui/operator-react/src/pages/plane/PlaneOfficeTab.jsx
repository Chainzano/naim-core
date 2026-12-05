import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import { fetchJson } from "../../app/api.js";
import { EmptyState, SummaryCard } from "../../components/common.jsx";
import {
  buildOfficeLayout,
  describeEvent,
  eventsChangeState,
  mergeLog,
  messageFlights,
  officeApiPath,
  officeSummary,
  placePeople,
} from "../../office.js";
import "../../office.css";

const EVENT_WAIT_MS = 20000;
const RETRY_MS = 5000;
// The controller does not hold the event request of an office on a remote
// node, so an empty answer can come at once. Then the next poll waits.
const QUICK_POLL_PAUSE_MS = 2000;
const FLIGHT_MS = 1400;
const ACTIVE_GOAL_STATES = new Set(["planning", "running", "merging", "needs_input"]);

function prefersReducedMotion() {
  return typeof window !== "undefined" && window.matchMedia?.("(prefers-reduced-motion: reduce)").matches;
}

function agentLabel(id) {
  const number = /(\d+)$/.exec(String(id || ""));
  return number ? number[1] : String(id || "?").slice(0, 2);
}

function OfficeBuilding({ layout, positions, agents, orchestrator, flights }) {
  const roomName = (id) => layout.roomsById[id]?.name || id;
  return (
    <svg
      className="office-building"
      viewBox={`0 -26 ${layout.width} ${layout.height + 30}`}
      role="img"
      aria-labelledby="office-building-title office-building-desc"
    >
      <title id="office-building-title">Agent office building</title>
      <desc id="office-building-desc">
        {`Orchestrator in ${roomName(orchestrator?.room || "orchestrator")}. `}
        {agents.map((agent) => `${agent.id} (${agent.role}, ${agent.state}) in ${roomName(agent.room)}`).join(". ")}
      </desc>
      <path className="office-roof" d={`M 0 0 L ${layout.width / 2} -24 L ${layout.width} 0 Z`} />
      {layout.floors.map((floor) => (
        <g key={floor.name}>
          <rect className="office-floor" x="0" y={floor.y} width={layout.width} height={floor.height} />
          <text className="office-floor-label" x="14" y={floor.y + floor.height / 2 + 5}>{floor.name}</text>
          {floor.rooms.map((room) => (
            <g key={room.id}>
              <rect
                className={`office-room office-room-${room.kind}`}
                x={room.x}
                y={room.y}
                width={room.width}
                height={room.height}
              />
              <text className="office-room-label" x={room.x + 8} y={room.y + 18}>{room.name}</text>
            </g>
          ))}
        </g>
      ))}
      {positions.orchestrator ? (
        <g
          className={`office-person office-orchestrator is-${orchestrator?.state || "idle"}`}
          style={{ transform: `translate(${positions.orchestrator.x}px, ${positions.orchestrator.y}px)` }}
        >
          <title>{`orchestrator · ${orchestrator?.state || "idle"}`}</title>
          <rect x="-11" y="-11" width="22" height="22" transform="rotate(45)" />
          <text y="4">O</text>
        </g>
      ) : null}
      {agents.map((agent) =>
        positions[agent.id] ? (
          <g
            key={agent.id}
            className={`office-person office-agent is-${agent.state}`}
            style={{ transform: `translate(${positions[agent.id].x}px, ${positions[agent.id].y}px)` }}
          >
            <title>{`${agent.id} · ${agent.role} · ${agent.state}`}</title>
            <circle r="12" />
            <text y="4">{agentLabel(agent.id)}</text>
          </g>
        ) : null,
      )}
      {flights.map((flight) => (
        <circle
          key={flight.id}
          className={`office-flight is-${flight.kind}`}
          r="6"
          cx={flight.from.x}
          cy={flight.from.y}
          style={{
            "--office-dx": `${flight.to.x - flight.from.x}px`,
            "--office-dy": `${flight.to.y - flight.from.y}px`,
          }}
        />
      ))}
    </svg>
  );
}

export function PlaneOfficeTab({ planeName }) {
  const [state, setState] = useState(null);
  const [error, setError] = useState("");
  const [log, setLog] = useState([]);
  const [flights, setFlights] = useState([]);
  const [goalText, setGoalText] = useState("");
  const [answers, setAnswers] = useState({});
  const [busy, setBusy] = useState("");
  const layout = useMemo(() => buildOfficeLayout(state?.rooms || []), [state?.rooms]);
  const agents = state?.agents || [];
  const positions = useMemo(
    () => placePeople(layout, state?.agents || [], state?.orchestrator || {}),
    [layout, state?.agents, state?.orchestrator],
  );
  const view = useRef({});
  view.current = { layout, positions, agents };

  const refresh = useCallback(async () => {
    const next = await fetchJson(officeApiPath(planeName));
    setState(next);
    return next;
  }, [planeName]);

  useEffect(() => {
    let stopped = false;
    const controller = new AbortController();
    const wait = (ms) => new Promise((resolve) => window.setTimeout(resolve, ms));
    (async () => {
      let after = null;
      while (!stopped) {
        try {
          if (after === null) {
            const first = await refresh();
            const history = await fetchJson(officeApiPath(planeName, "log?limit=100"), { signal: controller.signal });
            setLog(mergeLog([], history.log || []));
            after = first.last_seq || 0;
            setError("");
          }
          const asked = Date.now();
          const batch = await fetchJson(
            officeApiPath(planeName, `events?after=${after}&wait_ms=${EVENT_WAIT_MS}`),
            { signal: controller.signal },
          );
          if (stopped) return;
          const events = batch.events || [];
          after = batch.last_seq ?? after;
          setError("");
          if (events.length === 0) {
            if (Date.now() - asked < QUICK_POLL_PAUSE_MS) await wait(QUICK_POLL_PAUSE_MS);
            continue;
          }
          setLog((current) => mergeLog(current, events));
          if (!prefersReducedMotion()) {
            const { layout: currentLayout, positions: currentPositions, agents: currentAgents } = view.current;
            const born = Date.now();
            const added = messageFlights(events, currentPositions, currentAgents, currentLayout).map((flight) => ({ ...flight, born }));
            if (added.length) setFlights((current) => [...current, ...added].slice(-24));
          }
          if (eventsChangeState(events)) await refresh();
        } catch (failure) {
          if (stopped || failure?.name === "AbortError") return;
          setError(failure?.message || "The office does not answer.");
          after = null;
          await wait(RETRY_MS);
        }
      }
    })();
    return () => {
      stopped = true;
      controller.abort();
    };
  }, [planeName, refresh]);

  useEffect(() => {
    if (flights.length === 0) return undefined;
    const timer = window.setTimeout(() => {
      const now = Date.now();
      setFlights((current) => current.filter((flight) => now - flight.born < FLIGHT_MS));
    }, FLIGHT_MS);
    return () => window.clearTimeout(timer);
  }, [flights]);

  const post = async (key, suffix, body) => {
    setBusy(key);
    try {
      await fetchJson(officeApiPath(planeName, suffix), { method: "POST", body: JSON.stringify(body) });
      setError("");
      await refresh();
      return true;
    } catch (failure) {
      setError(failure?.message || "The office refused the request.");
      return false;
    } finally {
      setBusy("");
    }
  };

  const submitGoal = async (event) => {
    event.preventDefault();
    const text = goalText.trim();
    if (text && (await post("goal", "goals", { text, origin: "operator" }))) setGoalText("");
  };

  const submitAnswer = async (event, goalId) => {
    event.preventDefault();
    const text = (answers[goalId] || "").trim();
    if (text && (await post(`answer-${goalId}`, `goals/${goalId}/answer`, { text }))) {
      setAnswers((current) => ({ ...current, [goalId]: "" }));
    }
  };

  if (!state) {
    return (
      <div className="dashboard-plane-detail-scroll">
        {error ? <div className="error-banner" role="alert">{error}</div> : null}
        <EmptyState title={error ? "Office not available" : "Loading office…"} detail={error ? "The page tries again in a few seconds." : ""} />
      </div>
    );
  }

  const summary = officeSummary(state);
  const pending = (state.approvals || []).filter((item) => item.state === "pending");
  const roomName = (id) => layout.roomsById[id]?.name || id;
  return (
    <div className="dashboard-plane-detail-scroll office-tab">
      <div className="summary-grid">
        <SummaryCard label="Agents" value={summary.agents} meta={`at most ${state.settings?.limits?.max_agents ?? "?"}`} />
        <SummaryCard label="Working now" value={summary.activeWorkers} meta={`at most ${state.settings?.limits?.max_active_workers ?? "?"} at the same time`} />
        <SummaryCard label="Open goals" value={summary.runningGoals} meta={`orchestrator ${state.orchestrator?.state || "idle"}`} />
        <SummaryCard label="Approvals" value={summary.waitingApprovals} meta="wait for you" />
      </div>
      {error ? <div className="error-banner" role="alert">{error}</div> : null}

      <section className="subpanel office-building-panel">
        <div className="subpanel-header">
          <h3>Office</h3>
          <span className="subpanel-meta">Each module, plane tool and agent has a room. Dots are messages.</span>
        </div>
        {/* On a narrow screen the building keeps a readable size and scrolls sideways. */}
        <div className="office-building-scroll" tabIndex={0} role="region" aria-label="Office building, scrolls sideways">
          <OfficeBuilding layout={layout} positions={positions} agents={agents} orchestrator={state.orchestrator} flights={flights} />
        </div>
      </section>

      <div className="panel-grid office-grid">
        <section className="subpanel">
          <div className="subpanel-header">
            <h3>Give a goal</h3>
            <span className="subpanel-meta">The orchestrator plans it and gives tasks to agents</span>
          </div>
          <form className="office-goal-form" onSubmit={submitGoal}>
            <label className="field-label" htmlFor="office-goal-text">Goal</label>
            <textarea
              id="office-goal-text"
              className="editor-textarea"
              value={goalText}
              maxLength={8000}
              rows={3}
              onChange={(event) => setGoalText(event.target.value)}
              placeholder="For example: collect the open defects of the release and write a short report"
            />
            <button className="ghost-button" type="submit" disabled={busy !== "" || !goalText.trim()}>Give goal</button>
          </form>
        </section>

        <section className="subpanel">
          <div className="subpanel-header">
            <h3>Approvals</h3>
            <span className="subpanel-meta">{pending.length} pending</span>
          </div>
          {pending.length === 0 ? (
            <p className="office-empty">No action waits for approval.</p>
          ) : (
            <ul className="office-list">
              {pending.map((approval) => (
                <li key={approval.id} className="list-card office-approval">
                  <div className="office-item-head">
                    <strong>{approval.kind === "role" ? "New role" : "Dangerous action"}</strong>
                    <span className="office-tag">{approval.goal_id}</span>
                  </div>
                  <p>{approval.summary}</p>
                  {approval.check_reason ? <p className="office-muted">Orchestrator check: {approval.check_reason}</p> : null}
                  <div className="toolbar">
                    <button className="ghost-button compact-button" type="button" disabled={busy !== ""} onClick={() => post(`approval-${approval.id}`, `approvals/${approval.id}`, { decision: "approve" })}>Approve</button>
                    <button className="ghost-button compact-button danger-button" type="button" disabled={busy !== ""} onClick={() => post(`approval-${approval.id}`, `approvals/${approval.id}`, { decision: "reject" })}>Reject</button>
                  </div>
                </li>
              ))}
            </ul>
          )}
        </section>

        <section className="subpanel">
          <div className="subpanel-header">
            <h3>Goals</h3>
            <span className="subpanel-meta">{(state.goals || []).length} recent</span>
          </div>
          {(state.goals || []).length === 0 ? (
            <p className="office-empty">No goals yet.</p>
          ) : (
            <ul className="office-list">
              {state.goals.map((goal) => (
                <li key={goal.id} className="list-card office-goal">
                  <div className="office-item-head">
                    <strong>{goal.id}</strong>
                    <span className={`office-tag is-${goal.state}`}>{goal.state}</span>
                  </div>
                  <p>{goal.text}</p>
                  {goal.result ? <p className="office-result">{goal.result}</p> : null}
                  {goal.state === "needs_input" ? (
                    <form className="office-answer-form" onSubmit={(event) => submitAnswer(event, goal.id)}>
                      <label className="field-label" htmlFor={`office-answer-${goal.id}`}>{goal.question}</label>
                      <input
                        id={`office-answer-${goal.id}`}
                        className="text-input"
                        value={answers[goal.id] || ""}
                        maxLength={8000}
                        onChange={(event) => setAnswers((current) => ({ ...current, [goal.id]: event.target.value }))}
                      />
                      <button className="ghost-button compact-button" type="submit" disabled={busy !== "" || !(answers[goal.id] || "").trim()}>Answer</button>
                    </form>
                  ) : null}
                  {ACTIVE_GOAL_STATES.has(goal.state) ? (
                    <button className="ghost-button compact-button" type="button" disabled={busy !== ""} onClick={() => post(`cancel-${goal.id}`, `goals/${goal.id}/cancel`, {})}>Cancel goal</button>
                  ) : null}
                </li>
              ))}
            </ul>
          )}
        </section>

        <section className="subpanel">
          <div className="subpanel-header">
            <h3>Agents</h3>
            <span className="subpanel-meta">{agents.length} in the office</span>
          </div>
          {agents.length === 0 ? (
            <p className="office-empty">The office starts agents when a goal has tasks.</p>
          ) : (
            <table className="office-table">
              <thead>
                <tr><th scope="col">Agent</th><th scope="col">Role</th><th scope="col">State</th><th scope="col">Room</th><th scope="col">Tokens</th></tr>
              </thead>
              <tbody>
                {agents.map((agent) => (
                  <tr key={agent.id}>
                    <td>{agent.id}</td>
                    <td>{agent.role}</td>
                    <td><span className={`office-tag is-${agent.state}`}>{agent.state}</span></td>
                    <td>{roomName(agent.room)}</td>
                    <td>{agent.tokens ?? 0}</td>
                  </tr>
                ))}
              </tbody>
            </table>
          )}
        </section>
      </div>

      <section className="subpanel">
        <div className="subpanel-header">
          <h3>Shared log</h3>
          <span className="subpanel-meta">Messages, actions, approvals and goals</span>
        </div>
        {log.length === 0 ? (
          <p className="office-empty">The log is empty.</p>
        ) : (
          <ol className="office-log" role="log" aria-label="Office shared log">
            {log.map((event) => {
              const line = describeEvent(event);
              return line ? (
                <li key={event.seq} className={`office-log-entry is-${line.tone}`}>
                  <span className="office-log-who">{line.who}</span>
                  <span className="office-log-text">{line.text}</span>
                </li>
              ) : null;
            })}
          </ol>
        )}
      </section>
    </div>
  );
}
