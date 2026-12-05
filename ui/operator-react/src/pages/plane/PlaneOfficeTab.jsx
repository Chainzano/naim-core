import { Suspense, lazy, useCallback, useEffect, useMemo, useRef, useState } from "react";
import { fetchJson } from "../../app/api.js";
import { EmptyState } from "../../components/common.jsx";
import {
  BUILDING_LEFT,
  BUILDING_RIGHT,
  FLOOR_HEIGHT,
  REST_ROOM_ID,
  ROOF_HEIGHT,
  SHAFT_RIGHT,
  KNOWLEDGE_ROOM_ID,
  TASK_BOARD_ROOM_ID,
  buildOfficeLayout,
  describeEvent,
  eventsChangeState,
  isAgentRoom,
  mergeLog,
  officeAlarms,
  officeApiPath,
  officeKeys,
  applicationTurns,
  rolePriorities,
  officeRoute,
  officeSummary,
  placePeople,
  pointAlong,
  routeLength,
  stairFlights,
  taskBoardCards,
} from "../../office.js";
import "../../office.css";

// The Markdown renderer loads only when a goal has an answer.
const GoalResult = lazy(() => import("./GoalResult.jsx"));

const EVENT_WAIT_MS = 20000;
const RETRY_MS = 5000;
// The controller does not hold the event request of an office on a remote
// node, so an empty answer can come at once. Then the next poll waits.
const QUICK_POLL_PAUSE_MS = 2000;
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

// A standing person. The feet are at (0, 0). A person with a cup holds it at
// the chest; from time to time the forearm turns at the elbow (11.5, -21)
// and lifts the cup to the mouth. The cup turns back, so it stays upright.
function StandingBody({ color, swing, cup }) {
  return (
    <>
      <circle className="office-head" cx="0" cy="-38" r="7" fill={color} />
      <rect x="-9" y="-29" width="18" height="17" rx="5" fill={color} />
      <rect x="-14" y="-28" width="5" height="15" rx="2.5" fill={color} transform={`rotate(${(-swing * 0.8).toFixed(1)} -11 -28)`} />
      {cup ? (
        <g className="office-arm-cup">
          <rect x="9" y="-28" width="5" height="9" rx="2.5" fill={color} />
          <g className="office-forearm">
            <rect x="9" y="-23" width="5" height="11" rx="2.5" fill={color} />
            <rect className="office-cup" x="8" y="-12" width="7" height="7" rx="1" />
          </g>
        </g>
      ) : (
        <rect x="9" y="-28" width="5" height="15" rx="2.5" fill={color} transform={`rotate(${(swing * 0.8).toFixed(1)} 11 -28)`} />
      )}
      <rect x="-8" y="-14" width="6" height="14" rx="2" fill={color} transform={`rotate(${swing.toFixed(1)} -5 -14)`} />
      <rect x="2" y="-14" width="6" height="14" rx="2" fill={color} transform={`rotate(${(-swing).toFixed(1)} 5 -14)`} />
    </>
  );
}

// A person who sits, seen from the side and facing right. The feet are at
// (0, 0) under the hips. At a desk the hands are on the keyboard; on the sofa
// they are on the knees.
function SeatedBody({ color, atDesk }) {
  return (
    <>
      <circle className="office-head" cx="1" cy="-45" r="7" fill={color} />
      <rect x="-7" y="-37" width="14" height="20" rx="5" fill={color} />
      <rect x="-5" y="-21" width="19" height="6" rx="3" fill={color} />
      <rect x="9" y="-17" width="6" height="17" rx="2" fill={color} />
      {atDesk ? (
        <rect className="office-arm-type" x="2" y="-34" width="17" height="5" rx="2.5" fill={color} transform="rotate(12 2 -32)" />
      ) : (
        <rect x="0" y="-33" width="5" height="14" rx="2.5" fill={color} transform="rotate(-35 2 -31)" />
      )}
    </>
  );
}

// A pictogram person. The lamp over the head is lit while the person works
// and dashed while the person waits. `delay` makes idle people move at
// different times.
function Figure({ place, color, label, state, className, title, delay = 0 }) {
  const swing = place.walking ? Math.sin(place.phase * 11) * 22 : 0;
  const bob = place.walking ? -Math.abs(Math.sin(place.phase * 11)) * 2 : 0;
  const works = WORKING_STATES.has(state);
  const seated = !place.walking && place.pose === "sit";
  const activity = place.walking ? "" : place.activity || "";
  const top = seated ? -7 : 0;
  return (
    <g className={className} transform={`translate(${place.x.toFixed(1)} ${(place.y + bob).toFixed(1)})`}>
      <title>{title}</title>
      <g
        className={`office-pose${activity ? ` is-${activity}` : ""}${works ? " is-working" : ""}`}
        style={{ "--office-delay": `${-delay}s` }}
      >
        {seated ? (
          <SeatedBody color={color} atDesk={activity === "desk"} />
        ) : (
          <StandingBody color={color} swing={swing} cup={activity === "coffee"} />
        )}
      </g>
      {works || state === "waiting" ? (
        <circle
          className={works ? "office-head-lamp is-lit" : "office-head-lamp"}
          cx="-18"
          cy={-54 + top}
          r="5"
          strokeDasharray={works ? undefined : "2 2"}
        />
      ) : null}
      <text x="-9" y={-50 + top} className="office-person-label">
        {isStopped(state) ? `${label} ✕` : place.walking ? `${label} →` : label}
      </text>
    </g>
  );
}

// A desk with a chair, a keyboard and a computer. `x` is the seat; `level` is
// the floor. The screen is lit while the person at the desk works.
function Desk({ x, level, lit }) {
  return (
    <g className="office-desk" aria-hidden="true" transform={`translate(${x.toFixed(1)} ${level})`}>
      <rect className="office-chair" x="-12" y="-40" width="3" height="23" rx="1" />
      <rect className="office-chair" x="-10" y="-20" width="18" height="3" rx="1" />
      <rect className="office-chair" x="-2" y="-17" width="3" height="15" />
      <rect className="office-chair" x="-9" y="-2" width="15" height="2" rx="1" />
      <rect className="office-desk-top" x="14" y="-30" width="42" height="4" rx="1" />
      <rect className="office-desk-top" x="16" y="-26" width="3" height="26" />
      <rect className="office-desk-top" x="51" y="-26" width="3" height="26" />
      <rect className="office-monitor" x="39" y="-35" width="4" height="5" />
      <rect className={lit ? "office-screen is-lit" : "office-screen"} x="30" y="-50" width="22" height="15" rx="1" />
      <rect className="office-keyboard-key" x="17" y="-32" width="12" height="2" />
    </g>
  );
}

// The Rest room: a coffee machine, a water cooler, a clock, a window, a sofa
// and a plant. The steam, the bubbles, the clock, the cloud and the plant move.
function RestRoomFurniture({ room, level }) {
  const right = room.x + room.width;
  return (
    <g aria-hidden="true">
      <text className="office-room-note" x={room.x + 12} y={room.y + 35}>free agents wait for tasks</text>
      <g className="office-coffee">
        <rect className="office-counter-top" x={room.x + 16} y={level - 30} width="44" height="30" />
        <rect className="office-machine" x={room.x + 24} y={level - 56} width="20" height="26" rx="2" />
        <rect className="office-machine-light" x={room.x + 39} y={level - 52} width="3" height="3" />
        <rect className="office-cup" x={room.x + 31} y={level - 37} width="6" height="6" rx="1" />
        {[0, 1, 2].map((index) => (
          <path
            key={index}
            className="office-steam"
            style={{ "--office-delay": `${-index * 0.6}s` }}
            d={`M ${room.x + 32 + index * 2} ${level - 40} q -3 -4 0 -8 q 3 -4 0 -8`}
          />
        ))}
      </g>
      <g className="office-cooler">
        <rect className="office-cooler-base" x={room.x + 94} y={level - 34} width="16" height="34" rx="2" />
        <rect className="office-cooler-bottle" x={room.x + 96} y={level - 56} width="12" height="22" rx="4" />
        <circle className="office-bubble" cx={room.x + 102} cy={level - 38} r="1.5" />
      </g>
      <g className="office-clock">
        <circle className="office-clock-face" cx={room.x + 182} cy={room.y + 34} r="9" />
        <line className="office-clock-hour" x1={room.x + 182} y1={room.y + 34} x2={room.x + 186} y2={room.y + 31} />
        <line
          className="office-clock-hand"
          style={{ transformOrigin: `${room.x + 182}px ${room.y + 34}px` }}
          x1={room.x + 182}
          y1={room.y + 34}
          x2={room.x + 182}
          y2={room.y + 27}
        />
      </g>
      <g className="office-window">
        <rect className="office-window-sky" x={right - 112} y={room.y + 24} width="76" height="22" />
        <ellipse className="office-cloud" cx={right - 100} cy={room.y + 33} rx="8" ry="3.5" />
        <line className="office-window-frame" x1={right - 74} x2={right - 74} y1={room.y + 24} y2={room.y + 46} />
        <rect className="office-window-frame" x={right - 112} y={room.y + 24} width="76" height="22" />
      </g>
      <g className="office-sofa">
        <rect x={right - 110} y={level - 32} width="80" height="14" rx="4" />
        <rect x={right - 114} y={level - 20} width="88" height="18" rx="5" />
        <rect x={right - 118} y={level - 28} width="8" height="26" rx="3" />
        <rect x={right - 30} y={level - 28} width="8" height="26" rx="3" />
      </g>
      <g className="office-plant" style={{ transformOrigin: `${right - 14}px ${level - 16}px` }}>
        <ellipse cx={right - 18} cy={level - 26} rx="3" ry="9" transform={`rotate(-25 ${right - 18} ${level - 26})`} />
        <ellipse cx={right - 14} cy={level - 29} rx="3" ry="10" />
        <ellipse cx={right - 10} cy={level - 26} rx="3" ry="9" transform={`rotate(25 ${right - 10} ${level - 26})`} />
      </g>
      <rect className="office-pot" x={right - 20} y={level - 16} width="12" height="16" rx="2" />
    </g>
  );
}

// A server rack with rows of lamps that blink at different times.
function ServerRack({ x, level, height = 80 }) {
  const units = Math.floor((height - 8) / 12);
  return (
    <g className="office-rack">
      <rect className="office-rack-body" x={x} y={level - height} width="26" height={height} rx="2" />
      {Array.from({ length: units }, (_, index) => (
        <g key={index}>
          <rect className="office-rack-unit" x={x + 3} y={level - height + 5 + index * 12} width="20" height="9" rx="1" />
          <circle
            className="office-led"
            style={{ "--office-delay": `${-((index * 0.37) % 1.6).toFixed(2)}s` }}
            cx={x + 18}
            cy={level - height + 9.5 + index * 12}
            r="1.6"
          />
        </g>
      ))}
    </g>
  );
}

const BOOK_WIDTHS = [5, 4, 6, 3, 5, 4, 6, 4, 5];
const BOOK_HEIGHTS = [14, 12, 15, 11, 13, 15, 12, 14, 13];
const BOOK_COLORS = ["#8c3b2f", "#2f5d7c", "#c4943c", "#3f6b46", "#6b4a7c", "#a3553a", "#41586b"];

// A bookshelf with four boards of books.
function Bookshelf({ x, level, seed }) {
  const width = 50;
  const height = 78;
  return (
    <g className="office-shelf">
      <rect className="office-shelf-body" x={x} y={level - height} width={width} height={height} rx="1" />
      {[0, 1, 2, 3].map((row) => {
        const board = level - height + 19 * (row + 1);
        let bookX = x + 4;
        const books = [];
        for (let index = 0; bookX < x + width - 8; index += 1) {
          const key = seed + row * 3 + index;
          const bookWidth = BOOK_WIDTHS[key % BOOK_WIDTHS.length];
          const bookHeight = BOOK_HEIGHTS[(key * 5) % BOOK_HEIGHTS.length];
          books.push(
            <rect
              key={index}
              x={bookX}
              y={board - bookHeight}
              width={bookWidth}
              height={bookHeight}
              fill={BOOK_COLORS[(key * 3) % BOOK_COLORS.length]}
            />,
          );
          bookX += bookWidth + 1;
        }
        return (
          <g key={row}>
            {books}
            <rect className="office-shelf-board" x={x} y={board} width={width} height="3" />
          </g>
        );
      })}
    </g>
  );
}

// The Knowledge Vault is the archive of the plane: bookshelves, a card index
// and the storage servers.
function KnowledgeArchive({ room, level }) {
  const right = room.x + room.width;
  const shelves = Math.max(1, Math.min(3, Math.floor((room.width - 130) / 54)));
  const cabinetX = room.x + 16 + shelves * 54 + 6;
  return (
    <g aria-hidden="true">
      {Array.from({ length: shelves }, (_, index) => (
        <Bookshelf key={index} x={room.x + 16 + index * 54} level={level} seed={index * 7} />
      ))}
      {cabinetX + 34 < right - 72 ? (
        <g className="office-cabinet">
          {[0, 1, 2].map((drawer) => (
            <g key={drawer}>
              <rect className="office-cabinet-drawer" x={cabinetX} y={level - 48 + drawer * 16} width="34" height="15" rx="1" />
              <rect className="office-cabinet-handle" x={cabinetX + 12} y={level - 42 + drawer * 16} width="10" height="3" rx="1" />
            </g>
          ))}
        </g>
      ) : null}
      <ServerRack x={right - 70} level={level} />
      <ServerRack x={right - 40} level={level} />
    </g>
  );
}

// A robot arm on a base. The arm turns at the shoulder.
function RobotArm({ x, level }) {
  const shoulderX = x + 30;
  const shoulderY = level - 40;
  return (
    <g className="office-robot">
      <rect className="office-metal-dark" x={x + 14} y={level - 10} width="32" height="10" rx="2" />
      <rect className="office-metal" x={x + 26} y={level - 40} width="8" height="30" />
      <g className="office-robot-arm" style={{ transformOrigin: `${shoulderX}px ${shoulderY}px` }}>
        <rect className="office-metal" x={shoulderX - 3} y={shoulderY - 30} width="6" height="32" rx="3" transform={`rotate(35 ${shoulderX} ${shoulderY})`} />
        <circle className="office-metal-dark" cx={shoulderX} cy={shoulderY} r="5" />
        <path className="office-gripper" d={`M ${shoulderX + 18} ${shoulderY - 25} l 6 -4 M ${shoulderX + 18} ${shoulderY - 25} l 7 2`} />
      </g>
    </g>
  );
}

// A conveyor belt with rollers and crates that move along it.
function Conveyor({ x, level, width }) {
  const top = level - 24;
  return (
    <g className="office-conveyor" style={{ "--office-belt": `${width - 22}px` }}>
      <rect className="office-metal-dark" x={x} y={top} width={width} height="8" rx="4" />
      {Array.from({ length: Math.floor(width / 18) }, (_, index) => (
        <circle key={index} className="office-roller" cx={x + 9 + index * 18} cy={top + 4} r="2.5" />
      ))}
      <rect className="office-metal" x={x + 8} y={top + 8} width="4" height="16" />
      <rect className="office-metal" x={x + width - 12} y={top + 8} width="4" height="16" />
      {[0, 1, 2].map((index) => (
        <rect
          key={index}
          className="office-crate"
          style={{ "--office-delay": `${-index * 2}s` }}
          x={x + 4}
          y={top - 14}
          width="14"
          height="14"
          rx="1"
        />
      ))}
    </g>
  );
}

// Two gears that turn against each other.
function Gears({ x, level }) {
  const gear = (cx, cy, r, reverse) => (
    <g className={reverse ? "office-gear is-reverse" : "office-gear"} style={{ transformOrigin: `${cx}px ${cy}px` }}>
      <circle className="office-gear-teeth" cx={cx} cy={cy} r={r} strokeDasharray="4 3" />
      <circle className="office-metal" cx={cx} cy={cy} r={r - 4} />
      <circle className="office-metal-dark" cx={cx} cy={cy} r="3" />
    </g>
  );
  return (
    <g>
      {gear(x + 16, level - 52, 14, false)}
      {gear(x + 36, level - 30, 10, true)}
      <rect className="office-metal-dark" x={x + 4} y={level - 10} width="44" height="10" rx="2" />
    </g>
  );
}

// A press: a frame with a piston that goes down and up.
function Press({ x, level }) {
  return (
    <g>
      <rect className="office-metal-dark" x={x} y={level - 72} width="44" height="8" rx="1" />
      <rect className="office-metal-dark" x={x} y={level - 64} width="6" height="64" />
      <rect className="office-metal-dark" x={x + 38} y={level - 64} width="6" height="64" />
      <rect className="office-metal-dark" x={x} y={level - 8} width="44" height="8" />
      <g className="office-piston">
        <rect className="office-metal" x={x + 19} y={level - 64} width="6" height="22" />
        <rect className="office-machine-light-plate" x={x + 10} y={level - 44} width="24" height="7" rx="1" />
      </g>
      <rect className="office-crate" x={x + 15} y={level - 20} width="14" height="12" rx="1" />
    </g>
  );
}

// The Hands floor: stylized machines and servers. A narrow room gets the
// machines that fit, from the left.
const HANDS_MACHINES = [
  { width: 60, draw: (x, level) => <RobotArm x={x} level={level} /> },
  { width: 150, draw: (x, level) => <Conveyor x={x} level={level} width={150} /> },
  { width: 50, draw: (x, level) => <Gears x={x} level={level} /> },
  { width: 44, draw: (x, level) => <Press x={x} level={level} /> },
  { width: 26, draw: (x, level) => <ServerRack x={x} level={level} /> },
  { width: 26, draw: (x, level) => <ServerRack x={x} level={level} /> },
];

function HandsMachines({ room, level }) {
  const limit = room.x + room.width - 24;
  let x = room.x + 70;
  const items = [];
  for (const [index, machine] of HANDS_MACHINES.entries()) {
    if (x + machine.width > limit) break;
    items.push(<g key={index}>{machine.draw(x, level)}</g>);
    x += machine.width + 22;
  }
  return <g aria-hidden="true">{items}</g>;
}

// The task board on the wall of the Task board room: one card for each open
// task, three columns of three places. A leased task has a green card.
function TaskBoard({ room, cards }) {
  const left = room.x + 36;
  const top = room.y + 27;
  return (
    <g className="office-board" data-cards={cards.length}>
      <rect className="office-board-frame" x={left} y={top} width="90" height="36" rx="1" />
      {cards.map((card, index) => (
        <rect
          key={card.id}
          className={card.state === "leased" ? "office-board-card is-leased" : "office-board-card"}
          x={left + 5 + (index % 3) * 28}
          y={top + 4 + Math.floor(index / 3) * 10.5}
          width="24"
          height="8"
          rx="1"
        />
      ))}
    </g>
  );
}

function OfficeBuilding({ planeName, layout, places, agents, orchestrator, tasks }) {
  const boardCards = taskBoardCards(tasks);
  const roomName = (id) => layout.roomsById[id]?.name || id;
  const occupied = new Set(Object.values(places).filter((place) => !place.walking).map((place) => place.room));
  const stateOf = { orchestrator: orchestrator?.state || "idle", ...Object.fromEntries(agents.map((agent) => [agent.id, agent.state])) };
  const litSeats = new Set(
    Object.entries(places)
      .filter(([id, place]) => !place.walking && place.seat && WORKING_STATES.has(stateOf[id]))
      .map(([, place]) => place.seat),
  );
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
        {`Task board: ${boardCards.length} task cards. `}
        {agents.map((agent) => `${agent.id} (${agent.role}, ${agent.state}) in ${roomName(agent.room)}`).join(". ")}
      </desc>
      <path className="office-roof" d={`M ${BUILDING_LEFT - 10} ${ROOF_HEIGHT} L ${(BUILDING_LEFT + BUILDING_RIGHT) / 2} 8 L ${BUILDING_RIGHT + 10} ${ROOF_HEIGHT} Z`} />
      <text className="office-roof-label" x={(BUILDING_LEFT + BUILDING_RIGHT) / 2} y={ROOF_HEIGHT - 10}>
        {`OFFICE · ${planeName}`}
      </text>
      {layout.floors.map((floor) => (
        <g key={`${floor.name}-${floor.index}`}>
          <rect className="office-floor" x={BUILDING_LEFT} y={floor.y} width={width} height={FLOOR_HEIGHT} />
          <text className="office-floor-number" x={BUILDING_LEFT - 8} y={floor.y + FLOOR_HEIGHT / 2 + 5}>
            {layout.floors.length - floor.index}
          </text>
          <line className="office-wall" x1={SHAFT_RIGHT} x2={SHAFT_RIGHT} y1={floor.y} y2={floor.y + FLOOR_HEIGHT - 50} />
          {floor.rooms.map((room) => (
            <g key={room.id}>
              {room.x > SHAFT_RIGHT + 1 ? <line className="office-partition" x1={room.x} x2={room.x} y1={room.y} y2={room.y + FLOOR_HEIGHT - 50} /> : null}
              <text className="office-room-label" x={room.x + 12} y={room.y + 20}>{room.name}</text>
              {room.id === REST_ROOM_ID ? <RestRoomFurniture room={room} level={floor.level} /> : null}
              {room.id === TASK_BOARD_ROOM_ID ? <TaskBoard room={room} cards={boardCards} /> : null}
              {room.id === KNOWLEDGE_ROOM_ID ? <KnowledgeArchive room={room} level={floor.level} /> : null}
              {room.kind === "plane" ? <HandsMachines room={room} level={floor.level} /> : null}
              {room.seats
                .filter((seat) => seat.activity === "desk")
                .map((seat) => (
                  <Desk key={seat.id} x={seat.x} level={floor.level} lit={litSeats.has(seat.id)} />
                ))}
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
      {agents.map((agent, index) =>
        places[agent.id] ? (
          <Figure
            key={agent.id}
            className={`office-person office-agent is-${agent.state}`}
            place={places[agent.id]}
            color={roleColor(agent.role, agent.state)}
            label={agentLabel(agent.id)}
            state={agent.state}
            title={`${agent.id} · ${agent.role} · ${agent.state}`}
            delay={index * 1.3}
          />
        ) : null,
      )}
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

function KeyBoard({ keys, turns }) {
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
                <small>{`${key.role} · P${key.priority} · ${key.state} · ${key.tokens} tok`}</small>
              </span>
            </li>
          ))}
        </ul>
      )}
      <p className="office-keyboard-note">A key on its hook: the agent is in the Rest room. A tag shows the room of the agent. P0 is the most important role.</p>
      {turns.length > 0 ? (
        <>
          <h4 className="office-keyboard-title">Application turns · by priority</h4>
          <ol className="office-turns">
            {turns.map((turn) => (
              <li key={turn.id} className={`office-turn is-${turn.state}`}>
                <strong>{`P${turn.priority} ${turn.role}`}</strong>
                <span>{`${turn.origin}: ${turn.title}`}</span>
                <small>{turn.state === "leased" ? `at the desk of ${agentLabel(turn.owner)}` : "waits for a free agent"}</small>
              </li>
            ))}
          </ol>
        </>
      ) : null}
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
  const [goalText, setGoalText] = useState("");
  const [answers, setAnswers] = useState({});
  const [busy, setBusy] = useState("");
  // Each state read gives new room objects. The layout changes only when the
  // set of rooms changes, so people can walk between two reads. Agent rooms
  // are not in the key: all of them are the one Rest room.
  // Each agent has its own desk: the work offices have one desk for each agent
  // that the office can start.
  const roomsKey = JSON.stringify((state?.rooms || []).filter((room) => !isAgentRoom(room.id)).map((room) => [room.id, room.name, room.kind]));
  const desks = Math.max(Number(state?.settings?.limits?.max_agents) || 0, (state?.agents || []).length);
  const layout = useMemo(
    () => buildOfficeLayout(JSON.parse(roomsKey).map(([id, name, kind]) => ({ id, name, kind })), desks),
    [roomsKey, desks],
  );
  const agents = state?.agents || [];
  const priorities = rolePriorities(state?.roles);
  const positions = useMemo(
    () => placePeople(layout, state?.agents || [], state?.orchestrator || {}),
    [layout, state?.agents, state?.orchestrator],
  );
  const places = useWalkers(layout, positions);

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
            Floor plan <small>A figure is an agent. A lit door lamp: somebody is in the room. At a desk: the agent works with the model.</small>
          </h3>
          {/* On a narrow screen the building keeps a readable size and scrolls sideways. */}
          <div className="office-building-scroll" tabIndex={0} role="region" aria-label="Office building, scrolls sideways">
            <OfficeBuilding
              planeName={planeName}
              layout={layout}
              places={places}
              agents={agents}
              orchestrator={state.orchestrator}
              tasks={Array.isArray(state.tasks) ? state.tasks : []}
            />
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
        <KeyBoard
          keys={officeKeys(layout, agents, positions, priorities)}
          turns={applicationTurns(state.tasks, priorities)}
        />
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
                  {goal.result ? (
                    <Suspense fallback={<p className="office-result is-plain">{goal.result}</p>}>
                      <GoalResult text={goal.result} />
                    </Suspense>
                  ) : null}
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
        <h3 className="logbook-title" id="office-log-title">Office logbook · shared log</h3>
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
