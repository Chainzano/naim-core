import { memo } from "react";
import { buildingHeight, buildingMark } from "../../campusCity.js";
import { workingShare } from "../../campus.js";

// Shared parts of the campus city: the defs of the wall patterns, one
// building of a skyline, a cooling tower and the lamps of a district.

// Patterns of the walls; the CSS fills refer to them by id.
export function CityDefs() {
  return (
    <svg className="campus-defs" aria-hidden="true" focusable="false">
      <defs>
        <pattern id="campus-w-off" width="4" height="5" patternUnits="userSpaceOnUse">
          <rect width="4" height="5" className="campus-wall" />
          <rect x="1" y="1.2" width="2" height="2.4" className="campus-window" />
        </pattern>
        <pattern id="campus-w-on" width="4" height="5" patternUnits="userSpaceOnUse">
          <rect width="4" height="5" className="campus-wall" />
          <rect x="1" y="1.2" width="2" height="2.4" className="campus-window is-lit" />
        </pattern>
        <pattern id="campus-hatch" width="4" height="4" patternUnits="userSpaceOnUse" patternTransform="rotate(45)">
          <rect width="4" height="4" className="campus-wall is-shade" />
          <line x1="0" y1="0" x2="0" y2="4" className="campus-hatch-line" />
        </pattern>
      </defs>
    </svg>
  );
}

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
