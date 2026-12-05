import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import { fetchJson } from "../../app/api.js";
import { EmptyState } from "../../components/common.jsx";
import {
  BUILDING_LEFT,
  BUILDING_RIGHT,
  FLOOR_HEIGHT,
  REST_ROOM_ID,
  ROOF_HEIGHT,
  SHAFT_RIGHT,
  buildOfficeLayout,
  describeEvent,
  eventsChangeState,
  isAgentRoom,
  mergeLog,
  messageFlights,
  officeAlarms,
  officeApiPath,
  officeKeys,
  officeRoute,
  officeSummary,
  placePeople,
  pointAlong,
  routeLength,
  stairFlights,
} from "../../office.js";
import "../../office.css";

const EVENT_WAIT_MS = 20000;
const RETRY_MS = 5000;
// The controller does not hold the event request of an office on a remote
// node, so an empty answer can come at once. Then the next poll waits.
const QUICK_POLL_PAUSE_MS = 2000;
const FLIGHT_MS = 1400;
const WALK_SPEED = 140;
const ACTIVE_GOAL_STATES = new Set(["planning", "running", "merging", "needs_input"]);
const WORKING_STATES = new Set(["working", "merging", "planning"]);
const ROLE_COLOR = {
  orchestrator: "var(--plate)",
  researcher: "var(--blue)",
  writer: "var(--line-training)",
  reviewer: "var(--line-knowledge)",
  operator: "var(--line-voice)",
  executor: "var(--line-voice)",
};
const OTHER_ROLE_COLOR = "#4f584d";
const STOPPED_COLOR = "#7d857b";
const LEGEND_ROLES = ["orchestrator", "researcher", "writer", "reviewer", "operator"];

function prefersReducedMotion() {
  return typeof window !== "undefined" && window.matchMedia?.("(prefers-reduced-motion: reduce)").matches;
}

function agentLabel(id) {
  const number = /(\d+)$/.exec(String(id || ""));
  return number ? `A${number[1]}` : String(id || "?").slice(0, 2);
}

function isStopped(state) {
  return state === "stopped" || state === "blocked" || state === "failed";
}

function roleColor(role, state) {
  return isStopped(state) ? STOPPED_COLOR : ROLE_COLOR[role] || OTHER_ROLE_COLOR;
}

// People walk from their old place to the new one when the office moves them
// to another room. The hook gives the place of each person at this frame.
function useWalkers(layout, targets) {
  const shown = useRef({});
  const walks = useRef({});
  const layoutRef = useRef(layout);
  const [, setFrame] = useState(0);

  useEffect(() => {
    const now = performance.now();
    const reduce = prefersReducedMotion();
    // A new building (the first read, or other rooms) puts people in place.
    const sameBuilding = layoutRef.current === layout;
    layoutRef.current = layout;
    for (const [id, target] of Object.entries(targets)) {
      // A person who walks now starts the new walk from the end of the old one.
      const from = walks.current[id]?.target || shown.current[id];
      const moved = from && (from.room !== target.room || Math.abs(from.x - target.x) > 1);
      if (!moved || reduce || !sameBuilding) {
        delete walks.current[id];
        shown.current[id] = target;
        continue;
      }
      const points = officeRoute(layout, from, target);
      walks.current[id] = { points, length: routeLength(points), start: now, target };
    }
    for (const id of Object.keys(shown.current)) {
      if (!targets[id]) {
        delete shown.current[id];
        delete walks.current[id];
      }
    }
    setFrame((value) => value + 1);
  }, [layout, targets]);

  useEffect(() => {
    let handle = 0;
    const tick = () => {
      const now = performance.now();
      let walking = false;
      for (const [id, walk] of Object.entries(walks.current)) {
        if (walkDistance(walk, now) >= walk.length) {
          shown.current[id] = walk.target;
          delete walks.current[id];
        } else {
          walking = true;
        }
      }
      setFrame((value) => value + 1);
      if (walking) handle = window.requestAnimationFrame(tick);
    };
    if (Object.keys(walks.current).length) handle = window.requestAnimationFrame(tick);
    return () => window.cancelAnimationFrame(handle);
  });

  const now = performance.now();
  const places = {};
  for (const id of Object.keys(targets)) {
    const walk = walks.current[id];
    places[id] = walk
      ? { ...pointAlong(walk.points, walkDistance(walk, now)), walking: true, phase: now / 1000 }
      : { ...(shown.current[id] || targets[id]), walking: false };
  }
  return places;
}

function walkDistance(walk, now) {
  return ((now - walk.start) / 1000) * WALK_SPEED;
}

// A pictogram person. The feet are at (0, 0). The lamp over the head is lit
// while the person works and dashed while the person waits.
function Figure({ place, color, label, state, className, title }) {
  const swing = place.walking ? Math.sin(place.phase * 11) * 22 : 0;
  const bob = place.walking ? -Math.abs(Math.sin(place.phase * 11)) * 2 : 0;
  const works = WORKING_STATES.has(state);
  return (
    <g className={className} transform={`translate(${place.x.toFixed(1)} ${(place.y + bob).toFixed(1)})`}>
      <title>{title}</title>
      <circle cx="0" cy="-38" r="7" fill={color} />
      <rect x="-9" y="-29" width="18" height="17" rx="5" fill={color} />
      <rect x="-14" y="-28" width="5" height="15" rx="2.5" fill={color} transform={`rotate(${(-swing * 0.8).toFixed(1)} -11 -28)`} />
      <rect x="9" y="-28" width="5" height="15" rx="2.5" fill={color} transform={`rotate(${(swing * 0.8).toFixed(1)} 11 -28)`} />
      <rect x="-8" y="-14" width="6" height="14" rx="2" fill={color} transform={`rotate(${swing.toFixed(1)} -5 -14)`} />
      <rect x="2" y="-14" width="6" height="14" rx="2" fill={color} transform={`rotate(${(-swing).toFixed(1)} 5 -14)`} />
      {works || state === "waiting" ? (
        <circle
          className={works ? "office-head-lamp is-lit" : "office-head-lamp"}
          cx="-18"
          cy="-54"
          r="5"
          strokeDasharray={works ? undefined : "2 2"}
        />
      ) : null}
      <text x="-9" y="-50" className="office-person-label">
        {isStopped(state) ? `${label} ✕` : place.walking ? `${label} →` : label}
      </text>
    </g>
  );
}

function OfficeBuilding({ planeName, layout, places, agents, orchestrator, flights }) {
  const roomName = (id) => layout.roomsById[id]?.name || id;
  const occupied = new Set(Object.values(places).filter((place) => !place.walking).map((place) => place.room));
  const aboveGround = layout.floors.filter((floor) => !floor.basement);
  const basement = layout.floors.find((floor) => floor.basement);
  const groundY = aboveGround[aboveGround.length - 1].y + FLOOR_HEIGHT;
  const width = BUILDING_RIGHT - BUILDING_LEFT;
  return (
    <svg
      className="office-building"
      viewBox={`0 0 ${layout.width} ${layout.height}`}
      role="img"
      aria-labelledby="office-building-title office-building-desc"
    >
      <title id="office-building-title">Agent office building</title>
      <desc id="office-building-desc">
        {`Building section with stairs on the left. Orchestrator in ${roomName(orchestrator?.room || "orchestrator")}. `}
        {agents.map((agent) => `${agent.id} (${agent.role}, ${agent.state}) in ${roomName(agent.room)}`).join(". ")}
      </desc>
      <defs>
        <pattern id="office-earth" width="10" height="10" patternUnits="userSpaceOnUse" patternTransform="rotate(45)">
          <line x1="0" y1="0" x2="0" y2="10" className="office-earth-line" />
        </pattern>
      </defs>
      <path className="office-roof" d={`M ${BUILDING_LEFT - 10} ${ROOF_HEIGHT} L ${(BUILDING_LEFT + BUILDING_RIGHT) / 2} 8 L ${BUILDING_RIGHT + 10} ${ROOF_HEIGHT} Z`} />
      <text className="office-roof-label" x={(BUILDING_LEFT + BUILDING_RIGHT) / 2} y={ROOF_HEIGHT - 10}>
        {`OFFICE · ${planeName}`}
      </text>
      {basement ? <rect x="0" y={groundY} width={layout.width} height={basement.y - groundY} fill="url(#office-earth)" /> : null}
      {layout.floors.map((floor) => (
        <g key={`${floor.name}-${floor.index}`}>
          <rect className={floor.basement ? "office-floor is-basement" : "office-floor"} x={BUILDING_LEFT} y={floor.y} width={width} height={FLOOR_HEIGHT} />
          <text className="office-floor-number" x={BUILDING_LEFT - 8} y={floor.y + FLOOR_HEIGHT / 2 + 5}>
            {floor.basement ? "−1" : aboveGround.length - floor.index}
          </text>
          <line className="office-wall" x1={SHAFT_RIGHT} x2={SHAFT_RIGHT} y1={floor.y} y2={floor.y + FLOOR_HEIGHT - 50} />
          {floor.rooms.map((room) => (
            <g key={room.id}>
              {room.x > SHAFT_RIGHT + 1 ? <line className="office-partition" x1={room.x} x2={room.x} y1={room.y} y2={room.y + FLOOR_HEIGHT - 50} /> : null}
              <text className="office-room-label" x={room.x + 12} y={room.y + 20}>{room.name}</text>
              {room.id === REST_ROOM_ID ? (
                <>
                  <text className="office-room-note" x={room.x + 12} y={room.y + 35}>free agents wait for tasks</text>
                  <g className="office-sofa" aria-hidden="true">
                    <rect x={room.x + room.width - 110} y={room.y + FLOOR_HEIGHT - 36} width="80" height="14" rx="4" />
                    <rect x={room.x + room.width - 114} y={room.y + FLOOR_HEIGHT - 24} width="88" height="18" rx="5" />
                  </g>
                </>
              ) : null}
              <circle
                className={occupied.has(room.id) ? "office-door-lamp is-lit" : "office-door-lamp"}
                cx={room.x + room.width - 14}
                cy={room.y + 16}
                r="5"
              />
            </g>
          ))}
        </g>
      ))}
      <text className="office-stairs-label" x={(BUILDING_LEFT + SHAFT_RIGHT) / 2} y={ROOF_HEIGHT + 20}>STAIRS</text>
      {stairFlights(layout).map((flight) => (
        <g key={flight.key} aria-hidden="true">
          <path className="office-stair" d={flight.d} />
          <path className="office-stair-rail" d={flight.rail} />
        </g>
      ))}
      {places.orchestrator ? (
        <Figure
          className={`office-person office-orchestrator is-${orchestrator?.state || "idle"}`}
          place={places.orchestrator}
          color={ROLE_COLOR.orchestrator}
          label="O"
          state={orchestrator?.state || "idle"}
          title={`orchestrator · ${orchestrator?.state || "idle"}`}
        />
      ) : null}
      {agents.map((agent) =>
        places[agent.id] ? (
          <Figure
            key={agent.id}
            className={`office-person office-agent is-${agent.state}`}
            place={places[agent.id]}
            color={roleColor(agent.role, agent.state)}
            label={agentLabel(agent.id)}
            state={agent.state}
            title={`${agent.id} · ${agent.role} · ${agent.state}`}
          />
        ) : null,
      )}
      {flights.map((flight) => (
        <rect
          key={flight.id}
          className={`office-flight is-${flight.kind}`}
          x={flight.from.x - 8}
          y={flight.from.y - 4}
          width="16"
          height="8"
          rx="4"
          style={{
            "--office-dx": `${flight.to.x - flight.from.x}px`,
            "--office-dy": `${flight.to.y - flight.from.y}px`,
          }}
        />
      ))}
    </svg>
  );
}

function OfficeAnnunciator({ alarms }) {
  return (
    <ol className="annunciator" aria-label="Office annunciator">
      {alarms.map((alarm) => (
        <li key={alarm.key} className="annunciator-cell">
          <span
            className={alarm.tone === "off" ? "annunciator-window" : `annunciator-window is-${alarm.tone}`}
            aria-label={`${alarm.label}: ${alarm.tone === "off" ? "normal" : `alarm${alarm.detail ? `, ${alarm.detail}` : ""}`}`}
          >
            <span>{alarm.label}</span>
            {alarm.detail ? <small>{alarm.detail}</small> : null}
          </span>
        </li>
      ))}
    </ol>
  );
}

function KeyBoard({ keys }) {
  return (
    <section className="office-keyboard" aria-labelledby="office-keys-title">
      <h3 className="office-keyboard-title" id="office-keys-title">Key board · who is where</h3>
      {keys.length === 0 ? (
        <p className="office-keyboard-note">All hooks are empty. The office starts agents when a goal has tasks.</p>
      ) : (
        <ul className="office-keys">
          {keys.map((key) => (
            <li key={key.id} className={key.home ? "office-key is-home" : "office-key"}>
              <span className="office-key-hook" aria-hidden="true" />
              <span className="office-key-cord" aria-hidden="true" />
              <span className="office-key-tag" style={{ background: roleColor(key.role, key.state) }}>
                <strong>{agentLabel(key.id)}</strong>
                <span>{key.where}</span>
                <small>{`${key.role} · ${key.state} · ${key.tokens} tok`}</small>
              </span>
            </li>
          ))}
        </ul>
      )}
      <p className="office-keyboard-note">A key on its hook: the agent is in the Rest room. A tag shows the room of the agent.</p>
    </section>
  );
}

function Counter({ label, value, limit }) {
  const digits = String(Math.max(0, Number(value) || 0)).padStart(2, "0");
  return (
    <div className="office-counter" role="img" aria-label={`${label}: ${value} of ${limit}`}>
      <span className="counter-label">{label}</span>
      <span className="office-counter-digits" aria-hidden="true">
        {digits.split("").map((digit, index) => (
          <span key={index}>{digit}</span>
        ))}
      </span>
      <span className="counter-meta">{`of ${limit}`}</span>
    </div>
  );
}

function logKindClass(tone) {
  if (tone === "danger") return "logbook-kind is-danger";
  if (tone === "attention") return "logbook-kind is-attention";
  return "logbook-kind";
}

export function PlaneOfficeTab({ planeName }) {
  const [state, setState] = useState(null);
  const [error, setError] = useState("");
  const [log, setLog] = useState([]);
  const [flights, setFlights] = useState([]);
  const [goalText, setGoalText] = useState("");
  const [answers, setAnswers] = useState({});
  const [busy, setBusy] = useState("");
  // Each state read gives new room objects. The layout changes only when the
  // set of rooms changes, so people can walk between two reads. Agent rooms
  // are not in the key: all of them are the one Rest room.
  const roomsKey = JSON.stringify((state?.rooms || []).filter((room) => !isAgentRoom(room.id)).map((room) => [room.id, room.name, room.kind]));
  const layout = useMemo(() => buildOfficeLayout(JSON.parse(roomsKey).map(([id, name, kind]) => ({ id, name, kind }))), [roomsKey]);
  const agents = state?.agents || [];
  const positions = useMemo(
    () => placePeople(layout, state?.agents || [], state?.orchestrator || {}),
    [layout, state?.agents, state?.orchestrator],
  );
  const places = useWalkers(layout, positions);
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
  const limits = state.settings?.limits || {};
  const pending = (state.approvals || []).filter((item) => item.state === "pending");
  const questions = (state.goals || []).filter((goal) => goal.state === "needs_input");
  return (
    <div className="dashboard-plane-detail-scroll office-tab shield-stack">
      <section className="shield-section" aria-labelledby="office-alarms-title">
        <h3 className="shield-title" id="office-alarms-title">
          Office alarms <small>{`orchestrator ${state.orchestrator?.state || "idle"}`}</small>
        </h3>
        <OfficeAnnunciator alarms={officeAlarms(state, log)} />
        <div className="office-counters">
          <Counter label="Agents" value={summary.agents} limit={limits.max_agents ?? "?"} />
          <Counter label="Working now" value={summary.activeWorkers} limit={limits.max_active_workers ?? "?"} />
          <Counter label="Open goals" value={summary.runningGoals} limit={(state.goals || []).length} />
          <Counter label="Approvals" value={summary.waitingApprovals} limit={(state.approvals || []).length} />
        </div>
      </section>
      {error ? <div className="error-banner" role="alert">{error}</div> : null}

      {questions.map((goal) => (
        <section key={goal.id} className="office-phone" aria-labelledby={`office-phone-${goal.id}`}>
          <div className="office-phone-head">
            <svg width="44" height="44" viewBox="0 0 44 44" aria-hidden="true">
              <rect x="4" y="18" width="36" height="22" rx="4" className="office-phone-base" />
              <path d="M6 18 C 6 6, 38 6, 38 18 L 30 18 L 28 12 L 16 12 L 14 18 Z" className="office-phone-handset" />
              <circle cx="22" cy="29" r="6" className="office-phone-dial" />
            </svg>
            <div>
              <h3 id={`office-phone-${goal.id}`}>Direct line · orchestrator</h3>
              <span>{`Goal ${goal.id} waits for your answer`}</span>
            </div>
          </div>
          <form className="office-answer-form" onSubmit={(event) => submitAnswer(event, goal.id)}>
            <label className="office-phone-question" htmlFor={`office-answer-${goal.id}`}>{goal.question}</label>
            <div className="office-phone-row">
              <input
                id={`office-answer-${goal.id}`}
                className="text-input"
                value={answers[goal.id] || ""}
                maxLength={8000}
                onChange={(event) => setAnswers((current) => ({ ...current, [goal.id]: event.target.value }))}
              />
              <button className="office-phone-button" type="submit" disabled={busy !== "" || !(answers[goal.id] || "").trim()}>Answer</button>
            </div>
          </form>
        </section>
      ))}

      <div className="office-plan-row">
        <section className="shield-section office-plan" aria-labelledby="office-plan-title">
          <h3 className="shield-title" id="office-plan-title">
            Floor plan <small>A figure is an agent. A lit door lamp: somebody is in the room. Capsules are messages.</small>
          </h3>
          {/* On a narrow screen the building keeps a readable size and scrolls sideways. */}
          <div className="office-building-scroll" tabIndex={0} role="region" aria-label="Office building, scrolls sideways">
            <OfficeBuilding planeName={planeName} layout={layout} places={places} agents={agents} orchestrator={state.orchestrator} flights={flights} />
          </div>
          <ul className="office-legend">
            {LEGEND_ROLES.map((role) => (
              <li key={role}>
                <span className="office-legend-swatch" style={{ background: ROLE_COLOR[role] }} aria-hidden="true" /> {role}
              </li>
            ))}
            <li>Lamp over the head: lit = works, dashed = waits, none = free. ✕ = stopped. → = walks.</li>
          </ul>
        </section>
        <KeyBoard keys={officeKeys(layout, agents, positions)} />
      </div>

      <div className="office-papers">
        {pending.map((approval) => (
          <section key={approval.id} className="paper-form office-permit" aria-labelledby={`office-permit-${approval.id}`}>
            <span className="paper-form-number">{`Work permit № ${approval.id} · ${approval.kind === "role" ? "new role" : "dangerous action"}`}</span>
            <h3 id={`office-permit-${approval.id}`}>{approval.summary}</h3>
            <div className="paper-form-lines">
              <div>{`Goal ........ ${approval.goal_id || "—"}`}</div>
              <div>{`Signature 1 . ${approval.check_reason ? "✓ orchestrator" : "no orchestrator check"}`}</div>
              <div className="is-pending">Signature 2 . waits for you</div>
            </div>
            {approval.check_reason ? <p className="office-muted">Orchestrator check: {approval.check_reason}</p> : null}
            <div className="toolbar">
              <button className="primary-button" type="button" disabled={busy !== ""} onClick={() => post(`approval-${approval.id}`, `approvals/${approval.id}`, { decision: "approve" })}>Approve</button>
              <button className="ghost-button danger-button" type="button" disabled={busy !== ""} onClick={() => post(`approval-${approval.id}`, `approvals/${approval.id}`, { decision: "reject" })}>Reject</button>
            </div>
            {approval.check_reason ? <span className="paper-stamp" aria-hidden="true">Checked by<br />orchestrator</span> : null}
          </section>
        ))}

        <section className="paper-form office-order" aria-labelledby="office-order-title">
          <span className="paper-form-number">Order to the orchestrator</span>
          <h3 id="office-order-title">Give a goal</h3>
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
            <button className="primary-button" type="submit" disabled={busy !== "" || !goalText.trim()}>Give goal</button>
          </form>
        </section>
      </div>

      <section className="shield-section" aria-labelledby="office-goals-title">
        <h3 className="shield-title" id="office-goals-title">
          Time-card rack · goals <small>{`${(state.goals || []).length} recent`}</small>
        </h3>
        {(state.goals || []).length === 0 ? (
          <p className="office-empty">No goals yet.</p>
        ) : (
          <ul className="office-cards">
            {state.goals.map((goal) => (
              <li key={goal.id} className={`office-card is-${goal.state}`}>
                <span className="office-card-band">{goal.id}</span>
                <div className="office-card-body">
                  <div className="office-item-head">
                    <strong>{goal.text}</strong>
                    <span className={`office-tag is-${goal.state}`}>{goal.state}</span>
                  </div>
                  {goal.result ? <p className="office-result">{goal.result}</p> : null}
                  {ACTIVE_GOAL_STATES.has(goal.state) ? (
                    <button className="ghost-button compact-button" type="button" disabled={busy !== ""} onClick={() => post(`cancel-${goal.id}`, `goals/${goal.id}/cancel`, {})}>Cancel goal</button>
                  ) : null}
                </div>
              </li>
            ))}
          </ul>
        )}
      </section>

      <section className="logbook office-logbook" aria-labelledby="office-log-title">
        <h3 className="logbook-title" id="office-log-title">Pneumatic post station · shared log</h3>
        {log.length === 0 ? (
          <p className="logbook-empty">The log is empty.</p>
        ) : (
          <ol className="logbook-lines office-log" role="log" aria-label="Office shared log">
            {log.map((event) => {
              const line = describeEvent(event);
              return line ? (
                <li key={event.seq} title={line.text}>
                  <strong>{line.who}</strong> <span className={logKindClass(line.tone)}>{event.kind}</span> {line.text}
                </li>
              ) : null;
            })}
          </ol>
        )}
      </section>
    </div>
  );
}
