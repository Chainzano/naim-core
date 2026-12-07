import { Fragment } from "react";
import { STATUS_LABELS, statusTone, workingShare } from "../../campus.js";
import { foregroundPlanes, litWindows, nodeLoad, nodeTone, plantCells, plantHeat, shortName, sortPlants, towerFloors, walkerCount } from "../../campusCity.js";
import { Person } from "../../components/OfficeArt.jsx";
import { Building, coolerPath, SteamPuff, StreetLamp, StreetTree, StreetWalkers } from "./CampusCityParts.jsx";

const W = 1120;
const H = 760;
const GROUND = 680;
const FLOOR = 28;
const TOWER_WIDTH = 66;
const TOWER_GAP = 7;
const TOWER_X = 378;
const WIRE_Y = 270;
const SHOWN_PLANTS = 3;
const PLANT_WIDTH = 108;
const PLANT_STEP = 116;
const PLANT_HEIGHT = 175;
// A plant hall has four racks of ten servers; the engineer stands under them.
const RACKS = 4;
const RACK_UNITS = 10;
const UNIT_STEP = 10.4;
const ENGINEER_COLOR = "#3f6f8a";
const STREET_WALKERS = 8;

function onKeySelect(event, select) {
  if (event.key === "Enter" || event.key === " ") {
    event.preventDefault();
    select();
  }
}

function Tower({ plane, x, selected, dim, onSelect }) {
  const floors = towerFloors(plane.office?.agents);
  const top = GROUND - floors * FLOOR - 22;
  const stopped = plane.status === "stopped";
  const cols = 3;
  const gap = (TOWER_WIDTH - cols * 11) / (cols + 1);
  const lit = litWindows(plane.name, (floors - 1) * cols, stopped ? 0 : workingShare(plane.office) + 0.05);
  const needs = Number(plane.needs) || 0;
  const maxChars = Math.floor((TOWER_WIDTH + 4) / 7.6);
  const name = shortName(plane);
  const label = name.length > maxChars ? `${name.slice(0, maxChars - 1)}…` : name;
  const status = STATUS_LABELS[plane.status] || plane.status;
  const badgeX = x + TOWER_WIDTH - 10;
  const middle = top + 30 + Math.floor((floors - 1) / 2) * FLOOR;
  const select = () => onSelect(`plane:${plane.name}`);
  return (
    <g
      className={`campus-tower${selected ? " is-selected" : ""}${dim ? " is-dim" : ""}`}
      data-plane={plane.name}
      role="button"
      tabIndex={0}
      aria-pressed={selected}
      aria-label={`Building ${plane.name}: ${status}${needs ? `, ${needs} items need me` : ""}`}
      onClick={select}
      onKeyDown={(event) => onKeySelect(event, select)}
    >
      {plane.status === "alarm" ? (
        <>
          <circle className="campus-smoke" cx={x + 16} cy={top - 8} r="6" />
          <circle className="campus-smoke is-late" cx={x + 22} cy={top - 14} r="8" />
        </>
      ) : null}
      <rect className="campus-tower-body" x={x} y={top + 20} width={TOWER_WIDTH} height={GROUND - top - 20} />
      <rect className="campus-tower-roof" x={x - 2} y={top} width={TOWER_WIDTH + 4} height="22" rx="2" />
      <text className="campus-tower-name" x={x + TOWER_WIDTH / 2} y={top + 15}>{label}</text>
      <line className="campus-tower-mast" x1={x + TOWER_WIDTH / 2} y1={top} x2={x + TOWER_WIDTH / 2} y2={top - 12} />
      <circle className={`campus-roof-lamp ${statusTone(plane.status)}`} cx={x + TOWER_WIDTH / 2} cy={top - 16} r="5" />
      {plane.status === "slow" || plane.status === "updating" || plane.status === "starting" ? (
        <rect className="campus-mark is-slow" x={x - 2} y={top + 22} width={TOWER_WIDTH + 4} height="5" />
      ) : null}
      {lit.map((on, index) => {
        const floor = Math.floor(index / cols);
        const col = index % cols;
        return (
          <rect
            key={index}
            className={`campus-tower-window${on ? " is-lit" : ""}`}
            x={x + gap + col * (11 + gap)}
            y={top + 30 + floor * FLOOR}
            width="11"
            height="15"
            rx="1"
          />
        );
      })}
      {stopped ? (
        <>
          {Array.from({ length: floors - 1 }, (_, floor) => (
            <rect key={floor} className="campus-shutter" x={x + 4} y={top + 28 + floor * FLOOR} width={TOWER_WIDTH - 8} height="15" />
          ))}
          <rect className="campus-stopped-plate" x={x + TOWER_WIDTH / 2 - 32} y={middle} width="64" height="18" />
          <text className="campus-stopped-text" x={x + TOWER_WIDTH / 2} y={middle + 13}>STOPPED</text>
        </>
      ) : null}
      <rect className="campus-door" x={x + TOWER_WIDTH / 2 - 10} y={GROUND - 22} width="20" height="22" />
      {needs ? (
        <g className="campus-badge">
          <g transform={`rotate(8 ${badgeX} ${top - 30})`}>
            <rect className="campus-badge-paper" x={badgeX - 12} y={top - 46} width="24" height="30" rx="2" />
            <path className="campus-badge-lines" d={`M${badgeX - 7} ${top - 38}h14M${badgeX - 7} ${top - 32}h14M${badgeX - 7} ${top - 26}h9`} />
          </g>
          <circle className="campus-badge-ball" cx={badgeX + 14} cy={top - 46} r="10" />
          <text className="campus-badge-number" x={badgeX + 14} y={top - 42}>{needs}</text>
        </g>
      ) : null}
      {selected ? <rect className="campus-selected-tick" x={x - 4} y={GROUND + 4} width={TOWER_WIDTH + 8} height="6" /> : null}
    </g>
  );
}

// A power plant: the cooling tower and the hall with the server racks and
// its engineer. Each server is one unit with its LED, in the color of its
// load. The steam is in the layer over the street.
function PlantHall({ plant, x, selected, onSelect }) {
  const width = PLANT_WIDTH;
  const height = PLANT_HEIGHT;
  const hallY = GROUND - height;
  const { load } = plantHeat(plant);
  // 40 units fit the racks; the plate shows the other servers as "+N".
  const { cells, hidden } = plantCells(plant, RACKS * RACK_UNITS);
  const select = () => onSelect(`plant:${plant.name}`);
  const label = `Power plant ${plant.name}: ${plant.node_count || 0} servers, load ${Math.round(load * 100)}%` +
    `${Number(plant.hot_nodes) ? `, ${plant.hot_nodes} hot` : ""}${Number(plant.offline_nodes) ? `, ${plant.offline_nodes} offline` : ""}`;
  return (
    <g
      className={`campus-plant${selected ? " is-selected" : ""}`}
      role="button"
      tabIndex={0}
      aria-pressed={selected}
      aria-label={label}
      onClick={select}
      onKeyDown={(event) => onKeySelect(event, select)}
    >
      <path className="campus-cooler" d={coolerPath(x + 54, hallY, 70, 130)} />
      <rect className="campus-plant-hall" x={x} y={hallY} width={width} height={height} />
      <rect className="campus-plant-plate" x={x + 5} y={hallY + 5} width={width - 10} height="17" />
      <text className="campus-plant-name" x={x + 10} y={hallY + 18}>
        {plant.name} · {Math.round(load * 100)}%{hidden ? ` · +${hidden}` : ""}
      </text>
      {Array.from({ length: RACKS }, (_, rack) => (
        <rect key={`rack-${rack}`} className="campus-rack" x={x + 7 + rack * 24} y={hallY + 26} width="22" height={RACK_UNITS * UNIT_STEP + 3} rx="1" />
      ))}
      {cells.map((node, index) => {
        const ux = x + 9 + Math.floor(index / RACK_UNITS) * 24;
        const uy = hallY + 28 + (index % RACK_UNITS) * UNIT_STEP;
        return (
          <g key={node.name}>
            <rect className={`campus-server ${nodeTone(node)}`} x={ux} y={uy} width="18" height={UNIT_STEP - 1.6} rx="1">
              <title>{`${node.name}: ${node.offline ? "offline" : node.hot ? "hot" : "online"}, load ${Math.round(nodeLoad(node) * 100)}%`}</title>
            </rect>
            <circle className={`campus-server-led${node.offline ? " is-off" : node.hot ? " is-hot" : ""}`} cx={ux + 15} cy={uy + (UNIT_STEP - 1.6) / 2} r="1.4" />
          </g>
        );
      })}
      <Person x={x + 22} y={GROUND - 1} color={ENGINEER_COLOR} scale={0.5} />
    </g>
  );
}

// The district street (variant A, district level): a band with all planes,
// the planes that need the operator and the largest in front, the power
// plants with one rack unit for each server, lamps, trees and people who walk
// along the sidewalk (more people when more agents work).
export function CampusDistrictStreet({ district, planes, plants, order, selection, matches, onSelect }) {
  const front = foregroundPlanes(planes, 10);
  const frontSet = new Set(front.map((plane) => plane.name));
  const shownPlants = sortPlants(plants).slice(0, SHOWN_PLANTS);
  const hiddenPlants = plants.length - shownPlants.length;
  const bandWidth = 1080 / Math.max(1, planes.length);
  const selectedName = selection?.kind === "plane" ? selection.name : "";
  const selectedPlant = selection?.kind === "plant" ? selection.name : "";
  const hot = shownPlants.some((plant) => plantHeat(plant).hot);
  const lineStart = 16 + shownPlants.length * PLANT_STEP - 40;
  const line = `M${lineStart} ${GROUND - 240} L362 ${WIRE_Y} Q551 ${WIRE_Y + 22} 740 ${WIRE_Y} Q926 ${WIRE_Y + 22} 1112 ${WIRE_Y}`;
  return (
    <div className="campus-street-frame">
      <svg className="campus-district-street art-scene" viewBox={`0 0 ${W} ${H}`} role="group" aria-label={`District ${district.name}: ${planes.length} planes`}>
        <rect className="campus-sky" width={W} height={GROUND} />
        <rect className="campus-band" x="10" y="14" width="1100" height="196" rx="3" />
        <text className="campus-big-label" x="20" y="36">
          Avenue · all {planes.length} planes · {order === "needs" ? "needs first" : "stable order"}
        </text>
        <text className="campus-small-label" x="1100" y="36" textAnchor="end">blue mark = in front</text>
        <g role="img" aria-label={`All ${planes.length} buildings of ${district.name}`}>
          {planes.map((plane, index) => (
            <Building
              key={plane.name}
              plane={plane}
              x={20 + index * bandWidth}
              width={bandWidth}
              base={188}
              top={46}
              scale={13}
              max={136}
              selected={plane.name === selectedName}
              dim={matches ? !matches.has(plane.name) : false}
              front={frontSet.has(plane.name)}
            />
          ))}
        </g>
        <rect className="campus-ground" y={GROUND} width={W} height={H - GROUND} />
        <rect className="campus-sidewalk" y={GROUND} width={W} height="18" />
        <rect className="campus-street" y={GROUND + 18} width={W} height="24" />
        <line className="campus-lane" x1="0" y1={GROUND + 30} x2={W} y2={GROUND + 30} />
        {[362, 740, 1112].map((px) => (
          <path key={px} className="campus-pylon" d={`M${px - 12} ${GROUND} L${px} ${WIRE_Y - 6} L${px + 12} ${GROUND} M${px - 16} ${WIRE_Y + 6} h32`} />
        ))}
        <path className="campus-wire" d={line} />
        <path className={`campus-flow${hot ? " is-hot" : ""}`} d={line} />
        {front.map((plane, index) => {
          const cx = TOWER_X + index * (TOWER_WIDTH + TOWER_GAP) + 12;
          const top = GROUND - towerFloors(plane.office?.agents) * FLOOR - 22;
          return <path key={plane.name} className={`campus-flow${plane.status === "stopped" ? " is-idle" : hot ? " is-hot" : ""}`} d={`M${cx} ${WIRE_Y + 14} V${top - 2}`} />;
        })}
        {shownPlants.map((plant, index) => (
          <PlantHall key={plant.name} plant={plant} x={16 + index * PLANT_STEP} selected={plant.name === selectedPlant} onSelect={onSelect} />
        ))}
        {shownPlants.slice(1).map((plant, index) => (
          <StreetTree key={plant.name} x={16 + index * PLANT_STEP + PLANT_WIDTH + 4} base={GROUND + 12} size={1.2} />
        ))}
        {front.map((plane, index) => (
          <Tower
            key={plane.name}
            plane={plane}
            x={TOWER_X + index * (TOWER_WIDTH + TOWER_GAP)}
            selected={plane.name === selectedName}
            dim={matches ? !matches.has(plane.name) : false}
            onSelect={onSelect}
          />
        ))}
        {front.slice(1).map((plane, index) => (
          <StreetLamp key={plane.name} x={TOWER_X + (index + 1) * (TOWER_WIDTH + TOWER_GAP) - TOWER_GAP / 2} base={GROUND + 12} size={1.3} />
        ))}
        <text className="campus-big-label" x="16" y={GROUND + 66}>
          Power {shownPlants.map((plant) => plant.name).join(" ")}{hiddenPlants > 0 ? ` +${hiddenPlants}` : ""}
        </text>
        <text className="campus-big-label" x={TOWER_X} y={GROUND + 66}>
          Needs me and the largest · {front.length} of {planes.length}
        </text>
      </svg>
      <div className="campus-fx-layer" aria-hidden="true">
        {shownPlants.map((plant, index) => {
          const { hot, load } = plantHeat(plant);
          const x = 16 + index * PLANT_STEP;
          const top = GROUND - PLANT_HEIGHT;
          return (
            <Fragment key={plant.name}>
              <SteamPuff cx={x + 48} cy={top - 140} r={9 + load * 9} viewWidth={W} viewHeight={H} hot={hot} />
              <SteamPuff cx={x + 62} cy={top - 148} r={11 + load * 9} viewWidth={W} viewHeight={H} hot={hot} late />
            </Fragment>
          );
        })}
        <StreetWalkers seed={district.name} count={walkerCount(workingShare(district), STREET_WALKERS)} y={GROUND + 15} viewHeight={H} scale={0.6} />
      </div>
    </div>
  );
}
