import { memo, useCallback, useEffect, useMemo, useRef, useState } from "react";
import { fetchJson } from "../../app/api.js";
import { ORCHESTRATOR_COLOR, officeApiPath, pointAlong, roleColor, roleColors, routeLength } from "../../office.js";
import { workOrderDiff } from "../../campusActions.js";
import {
  DESKS_IN_ROW,
  DESKS_PER_OFFICE,
  MAX_BARS,
  MAX_SHOWN,
  ROOF_HEIGHT,
  ROOMS_LEFT,
  ROOMS_RIGHT,
  SHAFT_LEFT,
  VIEW_WIDTH,
  agentPlaces,
  agentTone,
  buildingLayout,
  buildingRoute,
  mailCount,
  stairFlights,
  taskCounts,
} from "../../planeBuilding.js";
import { WorkOrderPanel, useWorkOrder } from "./PlaneBlueprint.jsx";
import "../../planeBuilding.css";

// The rooms of a plane (campus stage 3): the plane page shows the section of
// the building, and the rooms are the tabs. The engine room is Status, the
// reception is Interaction, the knowledge floor is Knowledge, and the
// management floor with the offices is Office. A phone shows the tab strip.
// People walk between their desks, the rest room, the task board, the tools
// and the archive when the office moves them to another room.

const REFRESH_MS = 5000;
const NARROW_QUERY = "(max-width: 640px)";
const MAX_RACKS = 8;
// Walks: speed in view units per second, the time limits of one walk, and
// the most people that walk at the same time (the others go at once).
const WALK_SPEED = 260;
const MIN_WALK_MS = 900;
const MAX_WALK_MS = 4500;
const MAX_WALKERS = 48;
// The walker layer gives the arrivals to the building at most this often.
const ARRIVAL_FLUSH_MS = 250;

const TABS = {
  status: ["Status", "Plane, nodes, rollout, events"],
  interaction: ["Interaction", "Chat with the running model"],
  knowledge: ["Knowledge", "Vault graph and enrichment"],
  office: ["Office", "Agents, goals and approvals"],
};

function prefersReducedMotion() {
  return typeof window !== "undefined" && Boolean(window.matchMedia?.("(prefers-reduced-motion: reduce)").matches);
}

function useNarrowScreen() {
  const query = () => typeof window !== "undefined" && Boolean(window.matchMedia?.(NARROW_QUERY).matches);
  const [narrow, setNarrow] = useState(query);
  useEffect(() => {
    const media = window.matchMedia?.(NARROW_QUERY);
    if (!media) return undefined;
    const update = () => setNarrow(media.matches);
    media.addEventListener("change", update);
    return () => media.removeEventListener("change", update);
  }, []);
  return narrow;
}

// The office state for the section: asked every 5 seconds, not in a hidden tab.
function usePlaneOffice(planeName, enabled) {
  const [state, setState] = useState({ office: null, failed: false });
  useEffect(() => {
    if (!enabled) {
      setState({ office: null, failed: false });
      return undefined;
    }
    let stopped = false;
    let timer = 0;
    const load = async () => {
      if (document.visibilityState !== "hidden") {
        try {
          const office = await fetchJson(officeApiPath(planeName));
          if (!stopped) setState({ office, failed: false });
        } catch {
          // The section shows "office unavailable"; the Office room shows the error text.
          if (!stopped) setState((current) => ({ ...current, failed: true }));
        }
      }
      if (!stopped) timer = window.setTimeout(load, REFRESH_MS);
    };
    load();
    return () => {
      stopped = true;
      window.clearTimeout(timer);
    };
  }, [planeName, enabled]);
  return state;
}

// The walks of the people. A person whose place goes to another zone (desk,
// rest room, task board, tools, archive, reception) walks there; a person who
// walks now starts the new walk from the end of the old one. The first read,
// other floors, and the reduced motion setting put people in place at once.
function useWalks(layout, places) {
  const last = useRef({ key: "", places: {} });
  const [walks, setWalks] = useState({});
  useEffect(() => {
    const previous = last.current;
    last.current = { key: layout.key, places };
    if (previous.key !== layout.key || prefersReducedMotion()) {
      setWalks({});
      return;
    }
    const now = performance.now();
    setWalks((current) => {
      const next = {};
      let count = 0;
      for (const [id, target] of Object.entries(places)) {
        const running = current[id];
        const from = running ? running.target : previous.places[id];
        if (!from) continue;
        if (from.zone === target.zone) {
          if (running) {
            next[id] = running;
            count += 1;
          }
          continue;
        }
        if (count >= MAX_WALKERS) continue;
        const points = buildingRoute(layout, from, target);
        const length = routeLength(points);
        const duration = Math.min(Math.max((length / WALK_SPEED) * 1000, MIN_WALK_MS), MAX_WALK_MS);
        next[id] = { id, points, length, duration, start: now, target };
        count += 1;
      }
      return next;
    });
  }, [layout, places]);
  const arrive = useCallback((ids) => {
    setWalks((current) => {
      const next = { ...current };
      for (const id of ids) delete next[id];
      return next;
    });
  }, []);
  return [walks, arrive];
}

function walkPoint(walk, now) {
  const part = Math.min(Math.max((now - walk.start) / walk.duration, 0), 1);
  return pointAlong(walk.points, part * walk.length);
}

function walkTransform(point, now) {
  const bob = point.stairs ? 0 : -Math.abs(Math.sin(now / 90)) * 1.5;
  return `translate(${point.x.toFixed(1)} ${(point.y + bob).toFixed(1)})`;
}

// The walking people. The frames move the figures through their refs, so the
// building is not drawn again for each frame; the arrivals go to the building
// in groups.
function WalkerLayer({ walks, agentsById, colors, onArrive }) {
  const nodes = useRef(new Map());
  useEffect(() => {
    const list = Object.values(walks);
    if (!list.length) return undefined;
    const arrived = new Set();
    const pending = [];
    let flushed = performance.now();
    let handle = 0;
    const tick = (now) => {
      let active = 0;
      for (const walk of list) {
        if (arrived.has(walk.id)) continue;
        if (now - walk.start >= walk.duration) {
          arrived.add(walk.id);
          pending.push(walk.id);
          continue;
        }
        active += 1;
        nodes.current.get(walk.id)?.setAttribute("transform", walkTransform(walkPoint(walk, now), now));
      }
      if (pending.length && (!active || now - flushed >= ARRIVAL_FLUSH_MS)) {
        flushed = now;
        onArrive(pending.splice(0));
      }
      if (active) handle = window.requestAnimationFrame(tick);
    };
    handle = window.requestAnimationFrame(tick);
    return () => window.cancelAnimationFrame(handle);
  }, [walks, onArrive]);

  const now = performance.now();
  return (
    <g className="pb-walkers">
      {Object.values(walks).map((walk) => {
        const agent = agentsById.get(walk.id);
        return (
          <g
            key={walk.id}
            className="pb-walker"
            data-agent={walk.id}
            transform={walkTransform(walkPoint(walk, now), now)}
            ref={(node) => (node ? nodes.current.set(walk.id, node) : nodes.current.delete(walk.id))}
          >
            <Person x={0} y={0} color={roleColor(colors, agent?.role, agent?.state)} tone={agentTone(agent?.state)} />
            <title>{`${walk.id} → ${ZONE_NAMES[walk.target.zone]}`}</title>
          </g>
        );
      })}
    </g>
  );
}

const ZONE_NAMES = {
  desk: "desk",
  rest: "rest room",
  board: "task board",
  hands: "tools",
  knowledge: "archive",
  reception: "reception",
};

function short(text, max) {
  const value = String(text ?? "");
  return value.length > max ? `${value.slice(0, max - 1)}…` : value;
}

function plural(count, one, many) {
  return `${count} ${count === 1 ? one : many}`;
}

// Names of agents and instances differ at the end (analysis-053, infer-replica-2): keep both ends.
function shortId(text, max) {
  const value = String(text ?? "");
  if (value.length <= max) return value;
  const tail = Math.ceil((max - 1) / 2) + 1;
  return `${value.slice(0, max - 1 - tail)}…${value.slice(-tail)}`;
}

function onKeySelect(event, select) {
  if (event.key === "Enter" || event.key === " ") {
    event.preventDefault();
    select();
  }
}

// A room that is a tab: the frame shows the selection and the focus.
function RoomTab({ tab, selected, onSelect, x, y, width, height, label, children }) {
  return (
    <g
      className={`pb-room is-tab${selected ? " is-selected" : ""}`}
      role="tab"
      tabIndex={0}
      aria-selected={selected}
      aria-label={label}
      onClick={() => onSelect(tab)}
      onKeyDown={(event) => onKeySelect(event, () => onSelect(tab))}
    >
      <rect className="pb-room-frame" x={x} y={y} width={width} height={height} />
      {children}
    </g>
  );
}

// A room of the Office tab that is not a tab itself (a click opens Office).
function OfficeRoom({ x, y, width, height, selected, children }) {
  return (
    <g className={`pb-room${selected ? " is-selected" : ""}`} data-tab="office">
      <rect className="pb-room-frame" x={x} y={y} width={width} height={height} />
      {children}
    </g>
  );
}

function RoomLabel({ x, y, title, meta, end }) {
  return (
    <>
      <text className="pb-room-title" x={x + 8} y={y + 15}>{title}</text>
      {meta ? <text className="pb-room-meta" x={x + 8} y={y + 28}>{meta}</text> : null}
      {end ? <text className="pb-room-meta" x={end.x} y={y + 15} textAnchor="end">{end.text}</text> : null}
    </>
  );
}

function Person({ x, y, color, tone }) {
  return (
    <g className={`pb-person is-${tone}`}>
      <circle className="pb-head" cx={x} cy={y} r="3.4" style={{ fill: color }} />
      <rect className="pb-torso" x={x - 3.6} y={y + 4} width="7.2" height="9" rx="1.5" style={{ fill: color }} />
    </g>
  );
}

// The people who stand at a place of a zone and do not walk now.
function ZonePeople({ ids, places, agentsById, colors, idle = false }) {
  return ids.map((id) => {
    const place = places[id];
    const agent = agentsById.get(id);
    return (
      <g key={id}>
        <Person x={place.x} y={place.y} color={roleColor(colors, agent?.role, agent?.state)} tone={idle ? "idle" : agentTone(agent?.state)} />
        <title>{`${id} · ${agent?.role || "other"} · ${agent?.state || "idle"}`}</title>
      </g>
    );
  });
}

// An office: a desk for each agent. The person sits at the desk while the
// agent calls the model; an empty desk means the agent is in another room.
// An office is drawn again only when its people change (`seatedKey`), not on
// each arrival in another room. In the blueprint the last office of a role
// shows the new agents of the work order as outlines (`ghosts`) and the
// agents that leave (`leaving`, the last desks) as dashed desks.
const Office = memo(function Office({ office, box, seated, colors, ghosts = 0, leaving = 0 }) {
  const step = (box.width - 20) / DESKS_IN_ROW;
  const { x, width } = box;
  const { y } = box.floor;
  const at = (index) => ({ px: x + 10 + (index % DESKS_IN_ROW) * step + step / 2, py: y + 32 + Math.floor(index / DESKS_IN_ROW) * 26 });
  const shownGhosts = Math.min(ghosts, DESKS_PER_OFFICE - office.agents.length);
  const plan = [ghosts ? `+${ghosts} new` : "", leaving ? `−${leaving} leave` : ""].filter(Boolean).join(" · ");
  return (
    <>
      <RoomLabel
        x={x}
        y={y}
        title={`${office.role.toUpperCase()} · OFFICE ${office.number}`}
        end={{ x: x + width - 8, text: `${office.agents.length} agents · ${office.working} work · ${office.waiting} wait${office.failed ? ` · ${office.failed} failed` : ""}${plan ? ` · ${plan}` : ""}` }}
      />
      {office.agents.map((agent, index) => {
        const { px, py } = at(index);
        const atDesk = seated.has(agent.id);
        const tone = agentTone(agent.state);
        const leaves = index >= office.agents.length - leaving;
        return (
          <g key={agent.id}>
            <rect className="pb-desk" x={px - step / 2 + 2} y={py + 14} width={step - 4} height="4" />
            {atDesk ? <Person x={px} y={py} color={roleColor(colors, office.role, agent.state)} tone={tone} /> : null}
            {atDesk && tone !== "idle" ? <circle className={`pb-lamp is-${tone}`} cx={px + step / 2 - 4} cy={py - 2} r="2.2" /> : null}
            {leaves ? <rect className="pb-leaving" x={px - step / 2 + 1} y={py - 6} width={step - 2} height="25" /> : null}
            <title>{`${agent.id} · ${agent.role || "other"} · ${agent.state || "idle"}${atDesk ? "" : " · away from the desk"}${leaves ? " · leaves by the work order" : ""}`}</title>
          </g>
        );
      })}
      {Array.from({ length: shownGhosts }, (_, offset) => {
        const { px, py } = at(office.agents.length + offset);
        return (
          <g key={`ghost-${offset}`} className="pb-ghost">
            <rect x={px - step / 2 + 2} y={py + 14} width={step - 4} height="4" />
            <circle cx={px} cy={py} r="3.4" />
            <rect x={px - 3.6} y={py + 4} width="7.2" height="9" rx="1.5" />
            <title>{`new ${office.role} agent by the work order`}</title>
          </g>
        );
      })}
    </>
  );
}, (previous, next) =>
  previous.office === next.office && previous.box === next.box && previous.colors === next.colors && previous.seatedKey === next.seatedKey &&
  previous.ghosts === next.ghosts && previous.leaving === next.leaving);

const Books = memo(function Books({ x, y, width }) {
  const books = [];
  let left = x;
  for (let index = 0; left < x + width; index += 1) {
    const bookWidth = 4 + (index * 7) % 4;
    const height = 18 + (index * 5) % 9;
    books.push(<rect key={index} className={`pb-book is-${index % 5}`} x={left} y={y - height} width={bookWidth} height={height} />);
    left += bookWidth + 1;
  }
  return <g aria-hidden="true">{books}</g>;
});

export function PlaneBuildingSection({ planeName, office, officeFailed, llmPlane, officeEnabled, selectedTab, onSelectTab, instances, modelName, runtimeReady, interactionReady }) {
  const layout = useMemo(() => buildingLayout({ office, llmPlane, officeEnabled }), [office, llmPlane, officeEnabled]);
  const agents = useMemo(() => office?.agents || [], [office]);
  const agentsById = useMemo(() => new Map(agents.map((agent) => [agent.id, agent])), [agents]);
  const places = useMemo(() => {
    const planeRooms = new Set((office?.rooms || []).filter((room) => room.kind === "plane").map((room) => room.id));
    return agentPlaces(layout, agents, planeRooms);
  }, [layout, agents, office]);
  const [walks, arrive] = useWalks(layout, places);
  const walking = useMemo(() => new Set(Object.keys(walks)), [walks]);
  const colors = useMemo(() => roleColors(office?.roles || []), [office?.roles]);
  const tasks = taskCounts(office?.tasks || []);
  const mail = mailCount(office);
  const { floors, offices, hidden, showOffice, inner, boardLeft, restLeft, receptionRight } = layout;
  // The blueprint: the work order of the office and what it changes.
  const [blueprint, setBlueprint] = useState(false);
  const officeRoles = useMemo(() => office?.roles || [], [office?.roles]);
  const workOrder = useWorkOrder(planeName, officeRoles, blueprint && showOffice);
  const diff = useMemo(() => (blueprint && workOrder.order ? workOrderDiff(agents, workOrder.order) : {}), [blueprint, workOrder.order, agents]);
  const lastOffice = useMemo(() => {
    const last = {};
    for (const item of offices) last[item.role] = item.key;
    return last;
  }, [offices]);

  // The people of each zone in place order; the people who walk now are on the walker layer.
  const zones = { rest: [], board: [], knowledge: [], reception: [], hands: [] };
  const counts = { rest: 0, board: 0, knowledge: 0, reception: 0, hands: 0, desk: 0 };
  for (const [id, place] of Object.entries(places)) {
    counts[place.zone] += 1;
    if (place.zone !== "desk" && place.shown && !walking.has(id)) zones[place.zone].push(id);
  }
  const handsIds = Object.keys(places).filter((id) => places[id].zone === "hands" && places[id].shown);
  handsIds.sort((left, right) => places[left].x - places[right].x);

  const officeSelected = selectedTab === "office";
  const drawn = layout.boxes.size;
  const roofMeta = showOffice
    ? `${agents.length} agents · ${offices.length} offices · ${drawn} drawn${hidden.length ? ` · ${hidden.length} collapsed` : ""}`
    : officeEnabled && officeFailed ? "office unavailable" : officeEnabled ? "loading the office…" : "no office";
  const people = { places, agentsById, colors };

  const onClick = (event) => {
    const room = event.target.closest?.("[data-tab]");
    if (room) onSelectTab(room.dataset.tab);
  };

  const draw = (floor) => {
    const { y: fy, h } = floor;
    if (floor.key === "management" && !office) {
      return (
        <RoomTab tab="office" selected={officeSelected} onSelect={onSelectTab} x={ROOMS_LEFT} y={fy} width={inner} height={h}
          label={`Office: management, ${roofMeta}`}>
          <RoomLabel x={ROOMS_LEFT} y={fy} title="MANAGEMENT" meta={roofMeta} />
        </RoomTab>
      );
    }
    if (floor.key === "management") {
      const a = boardLeft;
      const b = restLeft;
      return (
        <RoomTab tab="office" selected={officeSelected} onSelect={onSelectTab} x={ROOMS_LEFT} y={fy} width={inner} height={h}
          label={`Office: management, task board, rest room and ${offices.length} offices`}>
          <RoomLabel x={ROOMS_LEFT} y={fy} title="MANAGEMENT" meta={`orchestrator · ${office.orchestrator?.state || "idle"}`} />
          <Person x={ROOMS_LEFT + 40} y={fy + 62} color={ORCHESTRATOR_COLOR} tone={agentTone(office.orchestrator?.state)} />
          <rect className="pb-desk" x={ROOMS_LEFT + 28} y={fy + 78} width="24" height="4" />
          <line className="pb-partition" x1={a} y1={fy} x2={a} y2={fy + h} />
          <RoomLabel x={a} y={fy} title="TASK BOARD" end={counts.board ? { x: b - 8, text: `${counts.board} at the board` } : null} />
          <rect className="pb-board" x={a + 12} y={fy + 22} width={b - a - 24} height={h - 50} />
          {[["To do", tasks.todo], ["Doing", tasks.doing], ["Done", tasks.done]].map(([name, count], index) => {
            const cw = (b - a - 40) / 3;
            const cx = a + 20 + index * (cw + 4);
            return (
              <g key={name}>
                <rect className="pb-card" x={cx} y={fy + 28} width={cw} height={h - 62} />
                <text className="pb-card-name" x={cx + cw / 2} y={fy + 42}>{name}</text>
                <text className="pb-card-count" x={cx + cw / 2} y={fy + 60}>{count}</text>
              </g>
            );
          })}
          <ZonePeople ids={zones.board} {...people} />
          <line className="pb-partition" x1={b} y1={fy} x2={b} y2={fy + h} />
          <RoomLabel x={b} y={fy} title="REST ROOM" end={{ x: ROOMS_RIGHT - 8, text: `${counts.rest} here${counts.rest > MAX_SHOWN.rest ? ` · ${MAX_SHOWN.rest} drawn` : ""}` }} />
          <rect className="pb-sofa" x={b + 14} y={fy + 74} width="70" height="10" rx="3" />
          <ZonePeople ids={zones.rest} {...people} idle />
        </RoomTab>
      );
    }
    if (floor.key === "knowledge") {
      return (
        <RoomTab tab="knowledge" selected={selectedTab === "knowledge"} onSelect={onSelectTab} x={ROOMS_LEFT} y={fy} width={inner} height={h}
          label="Knowledge: vault graph and enrichment">
          <RoomLabel x={ROOMS_LEFT} y={fy} title="KNOWLEDGE" meta={counts.knowledge ? `vault graph · ${counts.knowledge} reading` : "vault graph and enrichment"} />
          <Books x={ROOMS_LEFT + 330} y={fy + h - 10} width={inner - 350} />
          <ZonePeople ids={zones.knowledge} {...people} />
        </RoomTab>
      );
    }
    if (floor.kind === "work") {
      return floor.pair.map((item) => {
        const box = layout.boxes.get(item.key);
        const seated = new Set(item.agents.filter((agent) => places[agent.id]?.zone === "desk" && !walking.has(agent.id)).map((agent) => agent.id));
        const change = lastOffice[item.role] === item.key ? diff[item.role] : null;
        return (
          <OfficeRoom key={item.key} x={box.x} y={fy} width={box.width} height={h} selected={officeSelected}>
            <Office office={item} box={box} seated={seated} seatedKey={[...seated].join(",")} colors={colors}
              ghosts={change?.added || 0} leaving={Math.min(change?.removed || 0, item.agents.length)} />
          </OfficeRoom>
        );
      });
    }
    if (floor.key === "collapsed") {
      const bars = hidden.slice(0, MAX_BARS);
      const agentsHidden = hidden.reduce((total, item) => total + item.agents.length, 0);
      const workingHidden = hidden.reduce((total, item) => total + item.working, 0);
      return (
        <OfficeRoom x={ROOMS_LEFT} y={fy} width={inner} height={h} selected={officeSelected}>
          <RoomLabel x={ROOMS_LEFT} y={fy} title={`${plural(hidden.length, "MORE OFFICE", "MORE OFFICES")} · ${plural(Math.ceil(hidden.length / 2), "FLOOR", "FLOORS")}`} meta={`${agentsHidden} agents · ${workingHidden} work`} />
          {bars.map((item) => {
            const share = item.agents.length ? item.working / item.agents.length : 0;
            const barHeight = 6 + share * 26;
            return (
              <rect key={item.key} className="pb-bar" x={layout.bars.get(item.key)} y={fy + h - 10 - barHeight} width="8" height={barHeight}
                style={{ fill: roleColor(colors, item.role, "working") }}>
                <title>{`${item.role} office ${item.number}: ${item.agents.length} agents, ${item.working} work`}</title>
              </rect>
            );
          })}
        </OfficeRoom>
      );
    }
    if (floor.key === "hands") {
      return (
        <OfficeRoom x={ROOMS_LEFT} y={fy} width={inner} height={h} selected={officeSelected}>
          <RoomLabel x={ROOMS_LEFT} y={fy} title="HANDS · TOOLS" meta={`${counts.hands} agents at the tools`} />
          {handsIds.map((id, index) => {
            const mx = ROOMS_LEFT + 200 + index * 88;
            const agent = agentsById.get(id);
            return (
              <g key={id}>
                <rect className="pb-machine" x={mx} y={fy + 14} width="70" height="22" rx="2" />
                <circle className={`pb-lamp is-${walking.has(id) ? "waiting" : agentTone(agent?.state)}`} cx={mx + 9} cy={fy + 25} r="3" />
                <text className="pb-machine-text" x={mx + 16} y={fy + 29}>{shortId(id, 8)}</text>
              </g>
            );
          })}
          <ZonePeople ids={zones.hands} {...people} />
          {counts.hands > MAX_SHOWN.hands ? <text className="pb-room-meta" x={ROOMS_LEFT + 200 + MAX_SHOWN.hands * 88} y={fy + 29}>+{counts.hands - MAX_SHOWN.hands}</text> : null}
        </OfficeRoom>
      );
    }
    if (floor.key === "reception") {
      const split = receptionRight;
      return (
        <>
          {llmPlane ? (
            <RoomTab tab="interaction" selected={selectedTab === "interaction"} onSelect={onSelectTab} x={ROOMS_LEFT} y={fy} width={split - ROOMS_LEFT} height={h}
              label={`Interaction: reception, chat with the running model, ${interactionReady ? "ready" : "not ready"}`}>
              <RoomLabel x={ROOMS_LEFT} y={fy} title="RECEPTION · CHAT" meta={`${short(modelName || "no model", 40)} · ${interactionReady ? "ready" : "not ready"}`} />
              <rect className="pb-counter" x={ROOMS_LEFT + 40} y={fy + h - 30} width="120" height="22" />
              <Person x={ROOMS_LEFT + 100} y={fy + h - 48} color="var(--plate)" tone={interactionReady ? "working" : "waiting"} />
              <circle className={`pb-lamp is-${interactionReady ? "ready" : "waiting"}`} cx={split - 16} cy={fy + 12} r="5" />
              <ZonePeople ids={zones.reception} {...people} />
            </RoomTab>
          ) : null}
          {showOffice ? (
            <OfficeRoom x={split} y={fy} width={ROOMS_RIGHT - split} height={h} selected={officeSelected}>
              <RoomLabel x={split} y={fy} title="MAIL ROOM · PERMITS · QUESTIONS" meta={mail.total ? `${mail.total} papers wait for you` : "no papers"} />
              <rect className="pb-mailbox" x={split + 20} y={fy + 40} width="44" height="36" />
              {mail.total ? (
                <g className="pb-badge">
                  <rect className="pb-paper" x={split + 80} y={fy + 40} width="24" height="30" rx="2" transform={`rotate(8 ${split + 92} ${fy + 55})`} />
                  <circle className="pb-badge-ball" cx={split + 112} cy={fy + 40} r="10" />
                  <text className="pb-badge-number" x={split + 112} y={fy + 44}>{mail.total}</text>
                </g>
              ) : null}
            </OfficeRoom>
          ) : null}
        </>
      );
    }
    const racks = instances.slice(0, MAX_RACKS);
    return (
      <RoomTab tab="status" selected={selectedTab === "status"} onSelect={onSelectTab} x={ROOMS_LEFT} y={fy} width={inner} height={h}
        label={`Status: engine room, ${instances.length} instances, ${runtimeReady ? "ready" : "not ready"}`}>
        <RoomLabel x={ROOMS_LEFT} y={fy} title="ENGINE ROOM · RUNTIME" meta={`${short(modelName || "no model", 34)} · ${instances.length} instances`} />
        {racks.map((instance, index) => (
          <g key={instance.name}>
            <rect className="pb-rack" x={ROOMS_LEFT + 260 + index * 82} y={fy + 16} width="76" height={h - 26} rx="2" />
            <circle className={`pb-lamp is-${runtimeReady ? "ready" : "waiting"}`} cx={ROOMS_LEFT + 270 + index * 82} cy={fy + 28} r="3.2" />
            <text className="pb-rack-text" x={ROOMS_LEFT + 298 + index * 82} y={fy + 50}>{shortId(instance.name, 10)}</text>
            <text className="pb-rack-text is-dim" x={ROOMS_LEFT + 298 + index * 82} y={fy + 64}>{shortId(instance.node_name || "auto", 10)}</text>
          </g>
        ))}
        {instances.length > racks.length ? <text className="pb-room-meta" x={ROOMS_LEFT + 260 + racks.length * 82} y={fy + 50}>+{instances.length - racks.length}</text> : null}
      </RoomTab>
    );
  };

  const engine = floors[floors.length - 1];
  return (
    <div className="pb-section">
      {showOffice ? (
        <div className="pb-toolbar">
          <button type="button" className={`ghost-button pb-blueprint-button ${blueprint ? "is-active" : ""}`} aria-pressed={blueprint} onClick={() => setBlueprint(!blueprint)}>
            Blueprint · work order
          </button>
          {blueprint ? <span className="pb-toolbar-note">Blueprint mode: the building shows the work order before you sign it.</span> : null}
        </div>
      ) : null}
      <div className="pb-frame">
        <svg className={`pb-building${blueprint ? " is-blueprint" : ""}`} viewBox={`0 0 ${VIEW_WIDTH} ${layout.height}`} role="group" aria-label={`Building of ${planeName}`} onClick={onClick}>
          <rect className="pb-sky" width={VIEW_WIDTH} height={layout.height} />
          <rect className="pb-roof" x={SHAFT_LEFT - 8} y="8" width={ROOMS_RIGHT - SHAFT_LEFT + 16} height={ROOF_HEIGHT - 8} />
          <text className="pb-roof-name" x={SHAFT_LEFT + 8} y="32">{planeName}</text>
          <text className="pb-roof-meta" x={ROOMS_RIGHT - 8} y="32" textAnchor="end">{roofMeta}</text>
          <g aria-hidden="true">
            <rect className="pb-shaft" x={SHAFT_LEFT} y={ROOF_HEIGHT + 8} width={ROOMS_LEFT - SHAFT_LEFT} height={engine.y - ROOF_HEIGHT - 8} />
            {stairFlights(layout).map((flight) => <path key={flight.key} className="pb-stairs" d={flight.d} />)}
          </g>
          <g role="tablist" aria-label="Plane detail tabs">
            {floors.map((floor) => (
              <g key={floor.key}>
                <line className="pb-slab" x1={SHAFT_LEFT} y1={floor.y} x2={ROOMS_RIGHT} y2={floor.y} />
                <text className="pb-floor-number" x={SHAFT_LEFT - 20} y={floor.y + floor.h / 2 + 5}>{floor.label}</text>
                {draw(floor)}
              </g>
            ))}
          </g>
          <rect className="pb-ground" x="0" y={layout.height - 18} width={VIEW_WIDTH} height="18" />
        </svg>
        {/* The walkers have their own layer: a moving person does not paint the building again. */}
        <svg className="pb-walker-layer" viewBox={`0 0 ${VIEW_WIDTH} ${layout.height}`} aria-hidden="true">
          <WalkerLayer walks={walks} agentsById={agentsById} colors={colors} onArrive={arrive} />
        </svg>
      </div>
      {blueprint && showOffice ? (
        <WorkOrderPanel planeName={planeName} officeRoles={officeRoles} workOrder={workOrder} diff={diff} onClose={() => setBlueprint(false)} />
      ) : null}
      {showOffice ? (
        <p className="pb-legend">
          {Object.entries(colors).map(([role, color]) => (
            <span key={role}><i style={{ background: color }} />{role}</span>
          ))}
          <span><i className="is-orchestrator" />orchestrator</span>
          <span>lamp: <i className="is-lamp-working" />works <i className="is-lamp-waiting" />waits <i className="is-lamp-failed" />failed</span>
          <span>empty desk = the agent is in the rest room, at the task board, at the tools or in the archive</span>
        </p>
      ) : null}
    </div>
  );
}

// The plain tab strip for a phone.
function TabStrip({ tabs, selectedTab, onSelectTab }) {
  return (
    <div className="tab-strip" role="tablist" aria-label="Plane detail tabs">
      {tabs.map((tab) => (
        <button
          key={tab}
          className={`tab-button ${selectedTab === tab ? "is-active" : ""}`}
          type="button"
          role="tab"
          aria-selected={selectedTab === tab}
          onClick={() => onSelectTab(tab)}
        >
          <span className="tab-button-title">{TABS[tab][0]}</span>
          <span className="tab-button-meta">{TABS[tab][1]}</span>
        </button>
      ))}
    </div>
  );
}

export function PlaneRooms({ planeName, llmPlane, officeEnabled, selectedTab, onSelectTab, instances, modelName, runtimeReady, interactionReady }) {
  const narrow = useNarrowScreen();
  const { office, failed } = usePlaneOffice(planeName, officeEnabled && !narrow);
  if (narrow) {
    const tabs = ["status", ...(llmPlane ? ["interaction", "knowledge"] : []), ...(officeEnabled ? ["office"] : [])];
    return <TabStrip tabs={tabs} selectedTab={selectedTab} onSelectTab={onSelectTab} />;
  }
  return (
    <PlaneBuildingSection
      planeName={planeName}
      office={office}
      officeFailed={failed}
      llmPlane={llmPlane}
      officeEnabled={officeEnabled}
      selectedTab={selectedTab}
      onSelectTab={onSelectTab}
      instances={instances}
      modelName={modelName}
      runtimeReady={runtimeReady}
      interactionReady={interactionReady}
    />
  );
}
