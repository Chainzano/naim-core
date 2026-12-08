import { memo, useCallback, useEffect, useMemo, useRef, useState } from "react";
import { ORCHESTRATOR_COLOR, pointAlong, roleColor, roleColors, routeLength } from "../../office.js";
import { workOrderDiff } from "../../campusActions.js";
import { Bookshelf, Desk, FileCabinet, Person, RestRoomFurniture, SeatedBody, ServerRack, toolMachine } from "../../components/OfficeArt.jsx";
import {
  ART_SCALE,
  DRAWN_DESKS,
  MACHINES_LEFT,
  MAX_BARS,
  MAX_SHOWN,
  ROOF_HEIGHT,
  ROOMS_LEFT,
  ROOMS_RIGHT,
  SHAFT_LEFT,
  SHELF_STEP,
  SHELVES,
  SHELVES_LEFT,
  VIEW_WIDTH,
  agentPlaces,
  agentTone,
  buildingLayout,
  buildingRoute,
  deskSeat,
  mailCount,
  restRoomWidth,
  stairFlights,
  taskCounts,
} from "../../planeBuilding.js";
import { WorkOrderPanel, useWorkOrder } from "./PlaneBlueprint.jsx";
import "../../planeBuilding.css";

// The rooms of a plane (campus stage 3): the plane page shows the section of
// the building, and the rooms are the tabs. The engine room is Status, the
// reception is Interaction, the knowledge floor is Knowledge, and the
// management floor with the offices is Office. A phone shows the tab strip.
// The people and the furniture are the drawings of the Office tab: people sit
// at desks, rest on the sofa, drink coffee, stand at the task board, at the
// machines of the tools and at the bookshelves, and walk between them when
// the office moves them to another room.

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
// The receptionist of the Interaction room.
const RECEPTION_COLOR = "#5f6b73";
// WebKit paints all of a drawing again in each frame that has motion in it.
// The people move only when the building draws at most this many of them.
const LIVELY_PEOPLE = 24;

const TABS = {
  status: ["Status", "Plane, nodes, rollout, events"],
  interaction: ["Interaction", "Chat with the running model"],
  knowledge: ["Knowledge", "Vault graph and enrichment"],
  office: ["Office", "Agents, goals and approvals"],
};

function prefersReducedMotion() {
  return typeof window !== "undefined" && Boolean(window.matchMedia?.("(prefers-reduced-motion: reduce)").matches);
}

// A phone shows the tab strip and the Office tab draws the office.
export function useNarrowScreen() {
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
  const bob = point.stairs ? 0 : -Math.abs(Math.sin(now / 90)) * 1.2;
  return `translate(${point.x.toFixed(1)} ${(point.y + bob).toFixed(1)})`;
}

// The walking people. The frames move the figures through their refs, so the
// building is not drawn again for each frame; the legs swing by CSS; the
// arrivals go to the building in groups.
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
            <Person x={0} y={0} color={roleColor(colors, agent?.role, agent?.state)} tone={agentTone(agent?.state)} scale={ART_SCALE} walking />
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

// A drawing of the Office tab at the scale of the section. (x, y) is the
// floor under the drawing; the drawing gets x = 0 and level = 0.
function Scaled({ x, y, scale = ART_SCALE, children }) {
  return <g transform={`translate(${x.toFixed(1)} ${y.toFixed(1)}) scale(${scale})`}>{children}</g>;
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

// A person at a place of the section. `delay` makes the idle motion of
// people start at different times.
function ScenePerson({ id, place, agent, color, tone, delay = 0 }) {
  return (
    <g>
      <Person
        x={place.x}
        y={place.y}
        color={color}
        tone={tone ?? agentTone(agent?.state)}
        pose={place.pose}
        activity={place.activity}
        scale={ART_SCALE}
        delay={delay}
      />
      <title>{`${id} · ${agent?.role || "other"} · ${agent?.state || "idle"}`}</title>
    </g>
  );
}

// The people who stand or sit at the places of a zone and do not walk now.
function ZonePeople({ ids, places, agentsById, colors, idle = false }) {
  return ids.map((id, index) => {
    const agent = agentsById.get(id);
    return (
      <ScenePerson key={id} id={id} place={places[id]} agent={agent} color={roleColor(colors, agent?.role, agent?.state)}
        tone={idle ? "idle" : undefined} delay={index * 1.3} />
    );
  });
}

// An office: two rows of desks with chairs and computers. The agents at the
// drawn desks sit and type; their screens are lit while they work. The
// header counts all agents of the office; "+N at desks" are the agents at
// desks that have no drawn desk. An office is drawn again only when its
// people change (`seatedKey`), not on each arrival in another room. In the
// blueprint the last office of a role shows the new agents of the work order
// as outlines (`ghosts`) and the agents that leave as dashed desks.
const Office = memo(function Office({ office, box, seated, atDesks, colors, ghosts = 0, leaving = 0 }) {
  const { x, width } = box;
  const { y } = box.floor;
  const free = [];
  for (let slot = 0; slot < DRAWN_DESKS && free.length < ghosts; slot += 1) if (!seated.has(slot)) free.push(slot);
  const leavingSlots = Math.min(leaving, DRAWN_DESKS);
  const plan = [ghosts ? `+${ghosts} new` : "", leaving ? `−${leaving} leave` : ""].filter(Boolean).join(" · ");
  const more = Math.max(0, atDesks - DRAWN_DESKS);
  return (
    <>
      <RoomLabel
        x={x}
        y={y}
        title={`${office.role.toUpperCase()} · OFFICE ${office.number}`}
        end={{ x: x + width - 8, text: `${office.agents.length} agents · ${office.working} work · ${office.waiting} wait${office.failed ? ` · ${office.failed} failed` : ""}${plan ? ` · ${plan}` : ""}` }}
      />
      {Array.from({ length: DRAWN_DESKS }, (_, slot) => {
        const seat = deskSeat(box, slot);
        const agent = seated.get(slot);
        const tone = agent ? agentTone(agent.state) : "idle";
        return (
          <g key={slot}>
            <Scaled x={seat.x} y={seat.y}>
              <Desk x={0} level={0} lit={tone === "working"} />
            </Scaled>
            {agent ? (
              <ScenePerson id={agent.id} place={{ x: seat.x, y: seat.y, pose: "sit", activity: "desk" }} agent={agent}
                color={roleColor(colors, agent.role, agent.state)} delay={slot * 0.7} />
            ) : null}
            {slot >= DRAWN_DESKS - leavingSlots ? <rect className="pb-leaving" x={seat.x - 12} y={seat.y - 42} width="54" height="44" /> : null}
          </g>
        );
      })}
      {free.map((slot) => {
        const seat = deskSeat(box, slot);
        return (
          <g key={`ghost-${slot}`} className="pb-ghost">
            <Scaled x={seat.x} y={seat.y}>
              <SeatedBody color="none" atDesk />
            </Scaled>
            <title>{`new ${office.role} agent by the work order`}</title>
          </g>
        );
      })}
      {more ? <text className="pb-room-meta" x={x + width - 8} y={y + 28} textAnchor="end">+{more} more at desks</text> : null}
    </>
  );
}, (previous, next) =>
  sameOffice(previous.office, next.office) && previous.box === next.box && previous.colors === next.colors && previous.seatedKey === next.seatedKey &&
  previous.atDesks === next.atDesks && previous.ghosts === next.ghosts && previous.leaving === next.leaving);

// Each read of the office makes new office objects. The drawing of an office
// uses only these fields of it; its people are in `seatedKey`.
function sameOffice(left, right) {
  return left === right || (left.key === right.key && left.role === right.role && left.number === right.number &&
    left.agents.length === right.agents.length && left.working === right.working && left.waiting === right.waiting && left.failed === right.failed);
}

// The knowledge floor: bookshelves, a card index and two storage servers.
const KnowledgeShelves = memo(function KnowledgeShelves({ level }) {
  return (
    <Scaled x={SHELVES_LEFT} y={level}>
      <g aria-hidden="true">
        {Array.from({ length: SHELVES }, (_, index) => (
          <Bookshelf key={index} x={index * SHELF_STEP} level={0} seed={index * 7} />
        ))}
        <FileCabinet x={SHELVES * SHELF_STEP + 6} level={0} />
        <ServerRack x={SHELVES * SHELF_STEP + 52} level={0} />
        <ServerRack x={SHELVES * SHELF_STEP + 82} level={0} />
      </g>
    </Scaled>
  );
});

// The size of the drawing. "fit" shows the whole building on the screen; a
// number is the share of the column width. The choice stays in the browser.
export const BUILDING_SIZES = ["fit", 0.4, 0.6, 0.8, 1];
const BUILDING_SIZE_KEY = "naim.building.size";
// In fit mode this height of the screen stays free for the header of the page.
const FIT_MARGIN = 120;

function readBuildingSize() {
  try {
    const value = window.localStorage.getItem(BUILDING_SIZE_KEY);
    if (value === "fit") return "fit";
    const share = Number(value);
    return value && BUILDING_SIZES.includes(share) ? share : 1;
  } catch {
    return 1;
  }
}

// The CSS width of the drawing for a size. In fit mode the height of the
// drawing is the screen height less FIT_MARGIN, at most the column width.
export function buildingFrameWidth(size, viewWidth, viewHeight) {
  if (size === "fit") {
    const ratio = viewHeight > 0 ? viewWidth / viewHeight : 1;
    return `min(100%, calc((var(--vh) * 100 - ${FIT_MARGIN}px) * ${ratio.toFixed(4)}))`;
  }
  return `${Math.round(size * 100)}%`;
}

function BuildingSizeControl({ size, onSize }) {
  return (
    <div className="pb-size" role="group" aria-label="Size of the building">
      {BUILDING_SIZES.map((value) => (
        <button key={value} type="button" aria-pressed={size === value} onClick={() => onSize(value)}>
          {value === "fit" ? "Fit screen" : `${Math.round(value * 100)}%`}
        </button>
      ))}
    </div>
  );
}

export function PlaneBuildingSection({ planeName, office, officeFailed, llmPlane, officeEnabled, selectedTab, onSelectTab, instances, modelName, runtimeReady, interactionReady }) {
  const layout = useMemo(() => buildingLayout({ office, llmPlane, officeEnabled }), [office, llmPlane, officeEnabled]);
  const [size, setSize] = useState(readBuildingSize);
  const chooseSize = (value) => {
    setSize(value);
    try {
      window.localStorage.setItem(BUILDING_SIZE_KEY, String(value));
    } catch {
      // A browser without storage keeps the choice for this page only.
    }
  };
  const agents = useMemo(() => office?.agents || [], [office]);
  const agentsById = useMemo(() => new Map(agents.map((agent) => [agent.id, agent])), [agents]);
  const places = useMemo(() => {
    const planeRooms = new Set((office?.rooms || []).filter((room) => room.kind === "plane").map((room) => room.id));
    return agentPlaces(layout, agents, planeRooms);
  }, [layout, agents, office]);
  const [walks, arrive] = useWalks(layout, places);
  const walking = useMemo(() => new Set(Object.keys(walks)), [walks]);
  const colors = useMemo(() => roleColors(office?.roles || []), [office?.roles]);
  const tasks = taskCounts(office?.tasks || [], office?.task_counts);
  const mail = mailCount(office);
  const { floors, offices, hidden, showOffice, inner, boardLeft, restLeft, receptionRight, machines, hiddenMachines } = layout;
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
  let shownPeople = 0;
  for (const [id, place] of Object.entries(places)) {
    counts[place.zone] += 1;
    if (place.shown !== false) shownPeople += 1;
    if (place.zone !== "desk" && place.shown && !walking.has(id)) zones[place.zone].push(id);
  }

  const officeSelected = selectedTab === "office";
  const drawn = layout.boxes.size;
  const lively = shownPeople <= LIVELY_PEOPLE;
  const roofMeta = showOffice
    ? `${agents.length} agents · ${plural(offices.length, "office", "offices")} · ${drawn} drawn${hidden.length ? ` · ${hidden.length} collapsed` : ""}`
    : officeEnabled && officeFailed ? "office unavailable" : officeEnabled ? "loading the office…" : "no office";
  const people = { places, agentsById, colors };

  const onClick = (event) => {
    const room = event.target.closest?.("[data-tab]");
    if (room) onSelectTab(room.dataset.tab);
  };

  const draw = (floor) => {
    const { y: fy, h, level } = floor;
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
      const orchestrator = office.orchestrator?.state || "idle";
      return (
        <RoomTab tab="office" selected={officeSelected} onSelect={onSelectTab} x={ROOMS_LEFT} y={fy} width={inner} height={h}
          label={`Office: management, task board, rest room and ${plural(offices.length, "office", "offices")}`}>
          <RoomLabel x={ROOMS_LEFT} y={fy} title="MANAGEMENT" meta={`orchestrator · ${orchestrator}`} />
          <Scaled x={ROOMS_LEFT + 40} y={level}>
            <Desk x={0} level={0} lit={agentTone(orchestrator) === "working"} />
          </Scaled>
          <ScenePerson id="orchestrator" place={{ x: ROOMS_LEFT + 40, y: level, pose: "sit", activity: "desk" }}
            agent={{ role: "orchestrator", state: orchestrator }} color={ORCHESTRATOR_COLOR} />
          <Scaled x={a - 44} y={level}>
            <FileCabinet x={0} level={0} />
          </Scaled>
          <line className="pb-partition" x1={a} y1={fy} x2={a} y2={fy + h} />
          <RoomLabel x={a} y={fy} title="TASK BOARD" end={counts.board ? { x: b - 8, text: `${counts.board} at the board` } : null} />
          <rect className="pb-board" x={a + 12} y={fy + 22} width={b - a - 24} height="44" rx="2" />
          {[["To do", tasks.todo], ["Doing", tasks.doing], ["Done 24h", tasks.done]].map(([name, count], index) => {
            const cw = (b - a - 40) / 3;
            const cx = a + 20 + index * (cw + 4);
            return (
              <g key={name}>
                <rect className="pb-card" x={cx} y={fy + 27} width={cw} height="34" />
                <text className="pb-card-name" x={cx + cw / 2} y={fy + 39}>{name}</text>
                <text className="pb-card-count" x={cx + cw / 2} y={fy + 56}>{count}</text>
              </g>
            );
          })}
          <ZonePeople ids={zones.board} {...people} />
          <line className="pb-partition" x1={b} y1={fy} x2={b} y2={fy + h} />
          <RoomLabel x={b} y={fy} title="REST ROOM" end={{ x: ROOMS_RIGHT - 8, text: `${counts.rest} here${counts.rest > MAX_SHOWN.rest ? ` · ${MAX_SHOWN.rest} drawn` : ""}` }} />
          <g transform={`translate(${b} ${fy + 10}) scale(${ART_SCALE})`}>
            <RestRoomFurniture room={{ x: 0, y: 0, width: restRoomWidth(layout) }} level={(level - fy - 10) / ART_SCALE} note={false} />
          </g>
          <ZonePeople ids={zones.rest} {...people} idle />
        </RoomTab>
      );
    }
    if (floor.key === "knowledge") {
      return (
        <RoomTab tab="knowledge" selected={selectedTab === "knowledge"} onSelect={onSelectTab} x={ROOMS_LEFT} y={fy} width={inner} height={h}
          label="Knowledge: vault graph and enrichment">
          <RoomLabel x={ROOMS_LEFT} y={fy} title="KNOWLEDGE" meta={counts.knowledge ? `vault graph · ${counts.knowledge} reading` : "vault graph and enrichment"} />
          <KnowledgeShelves level={level} />
          <ZonePeople ids={zones.knowledge} {...people} />
        </RoomTab>
      );
    }
    if (floor.kind === "work") {
      return floor.pair.map((item) => {
        const box = layout.boxes.get(item.key);
        const seated = new Map();
        let atDesks = 0;
        for (const agent of item.agents) {
          const place = places[agent.id];
          if (place?.zone !== "desk") continue;
          atDesks += 1;
          if (place.shown && !walking.has(agent.id)) seated.set(place.slot, agent);
        }
        const seatedKey = [...seated].map(([slot, agent]) => `${slot}:${agent.id}:${agent.state}`).join(",");
        const change = lastOffice[item.role] === item.key ? diff[item.role] : null;
        return (
          <OfficeRoom key={item.key} x={box.x} y={fy} width={box.width} height={h} selected={officeSelected}>
            <Office office={item} box={box} seated={seated} seatedKey={seatedKey} atDesks={atDesks} colors={colors}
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
          {machines.map((machine) => (
            <g key={machine.name} className="pb-machine" data-tool={machine.name}>
              <Scaled x={machine.x} y={level}>
                <g aria-hidden="true">{toolMachine(machine.effect).draw(0, 0)}</g>
              </Scaled>
              <text className="pb-machine-label" x={machine.x} y={fy + 34}>{short(machine.name, 13)}</text>
              <title>{`${machine.name} · ${machine.effect || "tool"}`}</title>
            </g>
          ))}
          {machines.length ? null : <text className="pb-room-meta" x={MACHINES_LEFT} y={fy + 34}>no tools in the office settings</text>}
          {hiddenMachines > 0 ? <text className="pb-room-meta" x={ROOMS_RIGHT - 8} y={fy + 15} textAnchor="end">+{hiddenMachines} tools</text> : null}
          <ZonePeople ids={zones.hands} {...people} />
          {counts.hands > MAX_SHOWN.hands ? <text className="pb-room-meta" x={ROOMS_LEFT + 8} y={fy + 42}>+{counts.hands - MAX_SHOWN.hands} more at the tools</text> : null}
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
              <Scaled x={ROOMS_LEFT + 60} y={level}>
                <Desk x={0} level={0} lit={interactionReady} />
              </Scaled>
              <ScenePerson id="reception" place={{ x: ROOMS_LEFT + 60, y: level, pose: "sit", activity: "desk" }}
                agent={{ role: "reception", state: interactionReady ? "working" : "waiting" }} color={RECEPTION_COLOR} />
              <circle className={`pb-lamp is-${interactionReady ? "ready" : "waiting"}`} cx={split - 16} cy={fy + 12} r="5" />
              <ZonePeople ids={zones.reception} {...people} />
            </RoomTab>
          ) : null}
          {showOffice ? (
            <OfficeRoom x={split} y={fy} width={ROOMS_RIGHT - split} height={h} selected={officeSelected}>
              <RoomLabel x={split} y={fy} title="MAIL ROOM · PERMITS · QUESTIONS" meta={mail.total ? `${mail.total} papers wait for you` : "no papers"} />
              <rect className="pb-mailbox" x={split + 20} y={fy + 44} width="44" height="36" />
              {[0, 1, 2].map((row) => (
                <line key={row} className="pb-mailbox-slot" x1={split + 24} y1={fy + 54 + row * 9} x2={split + 60} y2={fy + 54 + row * 9} />
              ))}
              {mail.total ? (
                <g className="pb-badge">
                  <rect className="pb-paper" x={split + 80} y={fy + 44} width="24" height="30" rx="2" transform={`rotate(8 ${split + 92} ${fy + 59})`} />
                  <circle className="pb-badge-ball" cx={split + 112} cy={fy + 44} r="10" />
                  <text className="pb-badge-number" x={split + 112} y={fy + 48}>{mail.total}</text>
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
        {racks.map((instance, index) => {
          const rx = ROOMS_LEFT + 260 + index * 82;
          return (
            <g key={instance.name}>
              <circle className={`pb-lamp is-${runtimeReady ? "ready" : "waiting"}`} cx={rx + 4} cy={fy + 14} r="3.2" />
              <text className="pb-rack-label" x={rx + 12} y={fy + 18}>{shortId(instance.name, 10)}</text>
              <text className="pb-rack-label is-dim" x={rx + 12} y={fy + 30}>{shortId(instance.node_name || "auto", 10)}</text>
              <Scaled x={rx} y={level} scale={0.85}>
                <g aria-hidden="true">
                  <ServerRack x={0} level={0} height={82} />
                  <ServerRack x={30} level={0} height={82} />
                </g>
              </Scaled>
            </g>
          );
        })}
        {instances.length > racks.length ? <text className="pb-room-meta" x={ROOMS_LEFT + 260 + racks.length * 82} y={fy + 50}>+{instances.length - racks.length}</text> : null}
      </RoomTab>
    );
  };

  const engine = floors[floors.length - 1];
  return (
    <div className="pb-section">
      <div className="pb-toolbar">
        {showOffice ? (
          <button type="button" className={`ghost-button pb-blueprint-button ${blueprint ? "is-active" : ""}`} aria-pressed={blueprint} onClick={() => setBlueprint(!blueprint)}>
            Blueprint · work order
          </button>
        ) : null}
        {blueprint && showOffice ? <span className="pb-toolbar-note">Blueprint mode: the building shows the work order before you sign it.</span> : null}
        <BuildingSizeControl size={size} onSize={chooseSize} />
      </div>
      <div className="pb-frame" style={{ width: buildingFrameWidth(size, VIEW_WIDTH, layout.height) }}>
        <svg className={`pb-building art-scene${blueprint ? " is-blueprint" : ""}${lively ? " is-lively" : ""}`} viewBox={`0 0 ${VIEW_WIDTH} ${layout.height}`} role="group" aria-label={`Building of ${planeName}`} onClick={onClick}>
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
        <svg className="pb-walker-layer art-scene" viewBox={`0 0 ${VIEW_WIDTH} ${layout.height}`} aria-hidden="true">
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
          <span>lamp over the head: <i className="is-lamp-working" />works <i className="is-lamp-waiting" />waits <i className="is-lamp-failed" />failed</span>
          <span>machine of a tool: terminal reads, cabinet writes knowledge, gears internal, arm outside, press dangerous</span>
          <span>an office draws {DRAWN_DESKS} desks; an empty desk = the agent is in another room</span>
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

// `office` and `officeFailed` come from the office stream of the plane page.
export function PlaneRooms({ planeName, narrow, office, officeFailed, llmPlane, officeEnabled, selectedTab, onSelectTab, instances, modelName, runtimeReady, interactionReady }) {
  if (narrow) {
    const tabs = ["status", ...(llmPlane ? ["interaction", "knowledge"] : []), ...(officeEnabled ? ["office"] : [])];
    return <TabStrip tabs={tabs} selectedTab={selectedTab} onSelectTab={onSelectTab} />;
  }
  return (
    <PlaneBuildingSection
      planeName={planeName}
      office={office}
      officeFailed={officeFailed}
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
