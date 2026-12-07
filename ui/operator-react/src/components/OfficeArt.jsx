// The drawing parts of the agent office: people, furniture and machines.
// The Office tab, the building section of a plane and the campus streets
// use the same parts, so all views have the same look.
import "../officeArt.css";

// A standing person. The feet are at (0, 0). A person with a cup holds it at
// the chest; from time to time the forearm turns at the elbow (11.5, -21)
// and lifts the cup to the mouth. The cup turns back, so it stays upright.
export function StandingBody({ color, swing, cup }) {
  return (
    <>
      <circle className="office-head" cx="0" cy="-38" r="7" fill={color} />
      <rect x="-9" y="-29" width="18" height="17" rx="5" fill={color} />
      <rect className="office-arm is-left" x="-14" y="-28" width="5" height="15" rx="2.5" fill={color} transform={`rotate(${(-swing * 0.8).toFixed(1)} -11 -28)`} />
      {cup ? (
        <g className="office-arm-cup">
          <rect x="9" y="-28" width="5" height="9" rx="2.5" fill={color} />
          <g className="office-forearm">
            <rect x="9" y="-23" width="5" height="11" rx="2.5" fill={color} />
            <rect className="office-cup" x="8" y="-12" width="7" height="7" rx="1" />
          </g>
        </g>
      ) : (
        <rect className="office-arm is-right" x="9" y="-28" width="5" height="15" rx="2.5" fill={color} transform={`rotate(${(swing * 0.8).toFixed(1)} 11 -28)`} />
      )}
      <rect className="office-leg is-left" x="-8" y="-14" width="6" height="14" rx="2" fill={color} transform={`rotate(${swing.toFixed(1)} -5 -14)`} />
      <rect className="office-leg is-right" x="2" y="-14" width="6" height="14" rx="2" fill={color} transform={`rotate(${(-swing).toFixed(1)} 5 -14)`} />
    </>
  );
}

// A person who sits, seen from the side and facing right. The feet are at
// (0, 0) under the hips. At a desk the hands are on the keyboard; on the sofa
// they are on the knees.
export function SeatedBody({ color, atDesk }) {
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

// A desk with a chair, a keyboard and a computer. `x` is the seat; `level` is
// the floor. The screen is lit while the person at the desk works.
export function Desk({ x, level, lit }) {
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
export function RestRoomFurniture({ room, level, note = true }) {
  const right = room.x + room.width;
  return (
    <g aria-hidden="true">
      {note ? <text className="office-room-note" x={room.x + 12} y={room.y + 35}>free agents wait for tasks</text> : null}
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
export function ServerRack({ x, level, height = 80 }) {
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
export function Bookshelf({ x, level, seed }) {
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
export function KnowledgeArchive({ room, level }) {
  const right = room.x + room.width;
  const shelves = Math.max(1, Math.min(3, Math.floor((room.width - 130) / 54)));
  const cabinetX = room.x + 16 + shelves * 54 + 6;
  return (
    <g aria-hidden="true">
      {Array.from({ length: shelves }, (_, index) => (
        <Bookshelf key={index} x={room.x + 16 + index * 54} level={level} seed={index * 7} />
      ))}
      {cabinetX + 34 < right - 72 ? <FileCabinet x={cabinetX} level={level} /> : null}
      <ServerRack x={right - 70} level={level} />
      <ServerRack x={right - 40} level={level} />
    </g>
  );
}

// A robot arm on a base. The arm turns at the shoulder.
export function RobotArm({ x, level }) {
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
export function Conveyor({ x, level, width }) {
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
export function Gears({ x, level }) {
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
export function Press({ x, level }) {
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
export const HANDS_MACHINES = [
  { width: 60, draw: (x, level) => <RobotArm x={x} level={level} /> },
  { width: 150, draw: (x, level) => <Conveyor x={x} level={level} width={150} /> },
  { width: 50, draw: (x, level) => <Gears x={x} level={level} /> },
  { width: 44, draw: (x, level) => <Press x={x} level={level} /> },
  { width: 26, draw: (x, level) => <ServerRack x={x} level={level} /> },
  { width: 26, draw: (x, level) => <ServerRack x={x} level={level} /> },
];

export function HandsMachines({ room, level }) {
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

// A card index with three drawers.
export function FileCabinet({ x, level }) {
  return (
    <g className="office-cabinet">
      {[0, 1, 2].map((drawer) => (
        <g key={drawer}>
          <rect className="office-cabinet-drawer" x={x} y={level - 48 + drawer * 16} width="34" height="15" rx="1" />
          <rect className="office-cabinet-handle" x={x + 12} y={level - 42 + drawer * 16} width="10" height="3" rx="1" />
        </g>
      ))}
    </g>
  );
}

// A data terminal: a screen with a keyboard on a stand, next to a server rack.
export function DataTerminal({ x, level, lit = true }) {
  return (
    <g className="office-terminal">
      <rect className="office-metal-dark" x={x + 8} y={level - 34} width="4" height="34" />
      <rect className="office-metal-dark" x={x} y={level - 4} width="20" height="4" rx="1" />
      <rect className="office-desk-top" x={x - 4} y={level - 38} width="28" height="4" rx="1" />
      <rect className={lit ? "office-screen is-lit" : "office-screen"} x={x - 2} y={level - 60} width="24" height="18" rx="1" />
      <rect className="office-monitor" x={x + 8} y={level - 42} width="4" height="4" />
      <ServerRack x={x + 30} level={level} height={68} />
    </g>
  );
}

// The machine of a tool by its effect: a terminal reads, a card index writes
// knowledge, gears do internal work, a robot arm acts outside, and a press
// does a dangerous action. `width` is the place that the machine takes.
export const TOOL_MACHINES = {
  read: { width: 56, draw: (x, level) => <DataTerminal x={x + 2} level={level} /> },
  knowledge_write: { width: 40, draw: (x, level) => <FileCabinet x={x + 3} level={level} /> },
  internal: { width: 52, draw: (x, level) => <Gears x={x} level={level} /> },
  external: { width: 60, draw: (x, level) => <RobotArm x={x} level={level} /> },
  dangerous: { width: 44, draw: (x, level) => <Press x={x} level={level} /> },
};

export function toolMachine(effect) {
  return TOOL_MACHINES[effect] || { width: 26, draw: (x, level) => <ServerRack x={x} level={level} /> };
}

// A person of a scene. The feet are at (x, y). `pose` is stand or sit;
// `activity` gives the idle motion (desk, sofa, coffee, cooler, idle). The
// lamp over the head: lit while the person works, open while the person
// waits, red when the agent failed. A walking person swings the legs.
export function Person({ x, y, color, pose = "stand", activity = "", tone = "idle", scale = 1, delay = 0, walking = false }) {
  const seated = pose === "sit" && !walking;
  const top = seated ? -7 : 0;
  const move = walking ? "" : activity;
  return (
    <g
      className={`art-person is-${tone}${walking ? " is-walking" : ""}`}
      transform={`translate(${x.toFixed(1)} ${y.toFixed(1)})${scale === 1 ? "" : ` scale(${scale})`}`}
    >
      <g
        className={`office-pose${move ? ` is-${move}` : ""}${tone === "working" ? " is-working" : ""}`}
        style={{ "--office-delay": `${-delay}s` }}
      >
        {seated ? (
          <SeatedBody color={color} atDesk={move === "desk"} />
        ) : (
          <StandingBody color={color} swing={0} cup={move === "coffee"} />
        )}
      </g>
      {tone === "idle" ? null : <circle className={`art-head-lamp is-${tone}`} cx="-13" cy={-50 + top} r="4.5" />}
    </g>
  );
}
