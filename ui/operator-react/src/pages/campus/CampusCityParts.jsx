import { memo } from "react";
import { buildingHeight, buildingMark, litWindows, seededRandom, towerFloors } from "../../campusCity.js";
import { statusTone, workingShare } from "../../campus.js";
import { Person } from "../../components/OfficeArt.jsx";

// Shared parts of the campus city: one building of a skyline, a house of a
// front plane, trees, street lamps, walking people, a cooling tower and the
// lamps of a district. Skyline buildings use solid fills: SVG
// pattern fills on thousands of rects made WebKit take seconds to paint.

// One building of a skyline. Height = agents (log), lit part = working share,
// roof marker = alarm or slow, paper = needs the operator.
export const Building = memo(function Building({ plane, x, width, base, top, scale, max, selected, dim, front }) {
  const height = buildingHeight(plane.office?.agents, scale, max);
  const roof = base - height;
  const body = Math.max(0.9, width - Math.min(1.4, width * 0.2));
  const stopped = plane.status === "stopped";
  const lit = stopped ? 0 : height * workingShare(plane.office);
  const mark = buildingMark(plane);
  const markHeight = mark === "alarm" ? 3.2 : mark === "slow" ? 2.6 : 0;
  const className = `campus-building${selected ? " is-selected" : ""}${dim ? " is-dim" : ""}`;
  return (
    <g className={className} data-plane={plane.name}>
      <rect className="campus-hit" x={x} y={top} width={width} height={base - top} />
      <rect className={`campus-building-body${stopped ? " is-stopped" : ""}`} x={x} y={roof} width={body} height={height} />
      {lit ? <rect className="campus-lit" x={x} y={base - lit} width={body} height={lit} /> : null}
      {markHeight ? <rect className={`campus-mark is-${mark}`} x={x} y={roof - markHeight} width={body} height={markHeight} /> : null}
      {Number(plane.needs) > 0 ? (
        <rect className="campus-mark is-needs" x={x} y={roof - markHeight - 5} width={body} height="5" />
      ) : null}
      {front ? <rect className="campus-front-tick" x={x} y={base + 3} width={Math.max(2, width - 1)} height="5" /> : null}
      {selected ? <rect className="campus-selected-tick" x={x - 1} y={base + 1} width={body + 2} height="3" /> : null}
    </g>
  );
});

export function coolerPath(cx, base, width, height) {
  const p = (value) => value.toFixed(1);
  return `M${p(cx - width / 2)} ${p(base)} C ${p(cx - width * 0.3)} ${p(base - height * 0.45)}, ${p(cx - width * 0.3)} ${p(base - height * 0.72)}, ${p(cx - width * 0.38)} ${p(base - height)} L ${p(cx + width * 0.38)} ${p(base - height)} C ${p(cx + width * 0.3)} ${p(base - height * 0.72)}, ${p(cx + width * 0.3)} ${p(base - height * 0.45)}, ${p(cx + width / 2)} ${p(base)} Z`;
}

const LAMPS = [
  ["alarm", "alarm", "alarms"],
  ["slow", "slow", "slow"],
  ["needs", "needs", "need me"],
  ["stopped", "stopped", "stopped"],
];

export function DistrictLamps({ lamps }) {
  return (
    <span className="campus-district-lamps">
      {LAMPS.map(([key, tone, label]) => (
        <span key={key} className={`campus-district-lamp is-${tone}${lamps[key] ? " is-lit" : ""}`} title={`${lamps[key]} ${label}`}>
          <i aria-hidden="true" />
          {lamps[key]}
        </span>
      ))}
    </span>
  );
}

export function lampText(lamps) {
  return `${lamps.alarm} alarms, ${lamps.slow} slow, ${lamps.needs} need me, ${lamps.stopped} stopped`;
}

const HOUSE_WIDTH = 40;
const HOUSE_FLOOR = 9;
const HOUSE_COLS = 3;

// A house of a front plane on a district row: floors = agents (log, two to
// six), lit windows = working share, roof lamp = status, paper = needs the
// operator, shutters = stopped, smoke = alarm. (x, base) is the left corner
// at the sidewalk.
export const House = memo(function House({ plane, x, base, selected, dim }) {
  const floors = Math.max(2, Math.min(6, towerFloors(plane.office?.agents) - 2));
  const top = base - floors * HOUSE_FLOOR - 7;
  const stopped = plane.status === "stopped";
  const rows = floors - 1;
  const lit = litWindows(plane.name, rows * HOUSE_COLS, stopped ? 0 : workingShare(plane.office) + 0.05);
  const needs = Number(plane.needs) || 0;
  const middle = x + HOUSE_WIDTH / 2;
  return (
    <g className={`campus-house${selected ? " is-selected" : ""}${dim ? " is-dim" : ""}`} data-plane={plane.name}>
      {plane.status === "alarm" ? (
        <>
          <circle className="campus-smoke" cx={x + 10} cy={top - 6} r="4" />
          <circle className="campus-smoke is-late" cx={x + 15} cy={top - 11} r="5.5" />
        </>
      ) : null}
      <rect className="campus-house-body" x={x} y={top + 7} width={HOUSE_WIDTH} height={base - top - 7} />
      <rect className="campus-tower-roof" x={x - 2} y={top} width={HOUSE_WIDTH + 4} height="7" rx="1" />
      <line className="campus-house-mast" x1={middle} y1={top} x2={middle} y2={top - 5} />
      <circle className={`campus-roof-lamp ${statusTone(plane.status)}`} cx={middle} cy={top - 7.5} r="2.8" />
      {lit.map((on, index) => (
        <rect
          key={index}
          className={`campus-tower-window${on ? " is-lit" : ""}`}
          x={x + 5 + (index % HOUSE_COLS) * 11}
          y={top + 10 + Math.floor(index / HOUSE_COLS) * HOUSE_FLOOR}
          width="8"
          height="5.5"
        />
      ))}
      {stopped
        ? Array.from({ length: rows }, (_, row) => (
            <rect key={`shutter-${row}`} className="campus-shutter" x={x + 3} y={top + 9.5 + row * HOUSE_FLOOR} width={HOUSE_WIDTH - 6} height="6.5" />
          ))
        : null}
      <rect className="campus-door" x={middle - 4} y={base - 8} width="8" height="8" />
      {needs ? (
        <g className="campus-badge is-small">
          <rect className="campus-badge-paper" x={x + HOUSE_WIDTH - 7} y={top - 13} width="10" height="12" rx="1" transform={`rotate(8 ${x + HOUSE_WIDTH - 2} ${top - 7})`} />
          <circle className="campus-badge-ball" cx={x + HOUSE_WIDTH + 5} cy={top - 13} r="6" />
          <text className="campus-badge-number" x={x + HOUSE_WIDTH + 5} y={top - 10.5}>{needs > 99 ? "99+" : needs}</text>
        </g>
      ) : null}
      {selected ? <rect className="campus-selected-tick" x={x - 3} y={base + 1} width={HOUSE_WIDTH + 6} height="2.5" /> : null}
    </g>
  );
});

// A tree and a street lamp; (x, base) is the foot.
export function StreetTree({ x, base, size = 1 }) {
  return (
    <g className="campus-tree" aria-hidden="true" transform={`translate(${x} ${base}) scale(${size})`}>
      <rect className="campus-tree-trunk" x="-1.5" y="-12" width="3" height="12" />
      <circle className="campus-tree-crown" cx="0" cy="-17" r="8" />
      <circle className="campus-tree-crown is-light" cx="-2.5" cy="-19.5" r="4" />
    </g>
  );
}

export function StreetLamp({ x, base, size = 1 }) {
  return (
    <g className="campus-street-lamp" aria-hidden="true" transform={`translate(${x} ${base}) scale(${size})`}>
      <path className="campus-lamp-pole" d="M0 0 V-30 Q0 -34 5 -34" />
      <circle className="campus-lamp-light" cx="6" cy="-32" r="2.6" />
    </g>
  );
}

const WALKER_COLORS = ["#2f5d8a", "#8a4f2f", "#3f7a4f", "#6b4f8a", "#8a6f2f", "#5f6b73"];
// The box of a walking person around the feet at (0, 0).
const WALKER_BOX = { x: -15, y: -52, width: 30, height: 54 };

// The moving parts of a street are HTML elements in a layer over the drawing
// (class campus-fx-layer): WebKit paints a whole SVG again for each frame of
// an animation inside it, but a small element that moves by a CSS transform
// does not paint the drawing. The positions are in the units of the view
// (`viewWidth` x `viewHeight`) of the drawing under the layer.

// A puff of steam over a cooling tower; a still puff does not move.
export function SteamPuff({ cx, cy, r, viewWidth, viewHeight, hot = false, late = false, still = false }) {
  return (
    <span
      className={`campus-puff${hot ? " is-hot" : ""}${late ? " is-late" : ""}${still ? " is-still" : ""}`}
      style={{ left: `${(cx / viewWidth) * 100}%`, top: `${(cy / viewHeight) * 100}%`, width: `${((2 * r) / viewWidth) * 100}%` }}
    />
  );
}

// People who walk along a sidewalk at the height `y`. Each person is a
// small SVG that crosses the layer; the start and the speed come from
// `seed`, so they do not change between draws. With the reduced motion
// setting each person stands at the start place (--walk-part of the width).
export function StreetWalkers({ seed, count, y, viewHeight, scale }) {
  const next = seededRandom(seed);
  return Array.from({ length: count }, (_, index) => {
    const right = next() < 0.5;
    const seconds = 18 + next() * 16;
    const part = next();
    return (
      <svg
        key={index}
        className={`campus-walker art-scene${right ? "" : " is-left"}`}
        viewBox={`${WALKER_BOX.x} ${WALKER_BOX.y} ${WALKER_BOX.width} ${WALKER_BOX.height}`}
        style={{
          top: `${((y + WALKER_BOX.y * scale) / viewHeight) * 100}%`,
          height: `${((WALKER_BOX.height * scale) / viewHeight) * 100}%`,
          animationDuration: `${seconds.toFixed(1)}s`,
          animationDelay: `${(-part * seconds).toFixed(1)}s`,
          "--walk-part": (right ? part : 1 - part).toFixed(3),
        }}
      >
        <g transform={right ? undefined : "scale(-1 1)"}>
          <Person x={0} y={0} color={WALKER_COLORS[index % WALKER_COLORS.length]} walking />
        </g>
      </svg>
    );
  });
}
