import { Fragment, memo, useMemo } from "react";
import { Link } from "react-router";
import { compactCount, workingShare } from "../../campus.js";
import { districtLamps, foregroundPlanes, plantHeat, plantTone, seededRandom, sortPlants } from "../../campusCity.js";
import { Building, coolerPath, DistrictLamps, House, lampText, SteamPuff, StreetLamp, StreetTree, StreetWalkers } from "./CampusCityParts.jsx";

const SKY_BASE = 58;
const UNIT = 4;
const ROW_PLANTS = 4;
// The street of a district row: the view size, the sidewalk line and the
// houses of the front planes.
const ROW_WIDTH = 560;
const ROW_HEIGHT = 100;
const ROW_GROUND = 80;
const ROW_HOUSES = 4;

// The street of a district: the skyline of all planes behind (one bar for
// each plane, stretched to the width), in front the houses of the planes
// that need the operator and of the largest planes, trees and lamps, and a
// person on the sidewalk. A row has one walker and still steam: each moving
// element costs WebKit a frame part, and the site has many rows.
const AvenueScene = memo(function AvenueScene({ name, planes, selectedName, matches, label, decorative = false }) {
  const front = useMemo(() => foregroundPlanes(planes, ROW_HOUSES), [planes]);
  // Each district has its own street: the houses move a little, and a tree
  // or a lamp stands first, by the name of the district.
  const lots = useMemo(() => {
    const next = seededRandom(name);
    return Array.from({ length: ROW_HOUSES }, () => ({ shift: Math.round(next() * 28 - 14), treeFirst: next() < 0.5 }));
  }, [name]);
  const slot = ROW_WIDTH / ROW_HOUSES;
  const skyWidth = Math.max(1, planes.length) * UNIT;
  const dim = (plane) => (matches ? !matches.has(plane.name) : false);
  return (
    <div className="campus-avenue-scene">
      <svg
        className="campus-avenue-art"
        viewBox={`0 0 ${ROW_WIDTH} ${ROW_HEIGHT}`}
        {...(decorative ? { "aria-hidden": "true", focusable: "false" } : { role: "img", "aria-label": label })}
      >
        <rect className="campus-sky" width={ROW_WIDTH} height={ROW_GROUND} />
        <svg x="0" y="4" width={ROW_WIDTH} height={ROW_GROUND - 4} viewBox={`0 0 ${skyWidth} ${SKY_BASE}`} preserveAspectRatio="none">
          {planes.map((plane, index) => (
            <Building
              key={plane.name}
              plane={plane}
              x={index * UNIT}
              width={UNIT}
              base={SKY_BASE}
              top={4}
              scale={3.9}
              max={46}
              selected={plane.name === selectedName}
              dim={dim(plane)}
            />
          ))}
        </svg>
        <rect className="campus-sidewalk" y={ROW_GROUND} width={ROW_WIDTH} height="6" />
        <rect className="campus-street" y={ROW_GROUND + 6} width={ROW_WIDTH} height={ROW_HEIGHT - ROW_GROUND - 6} />
        <line className="campus-lane" x1="0" y1={ROW_GROUND + 13} x2={ROW_WIDTH} y2={ROW_GROUND + 13} />
        {front.map((plane, index) => {
          const { shift, treeFirst } = lots[index];
          const x = 24 + index * slot + shift;
          return (
            <Fragment key={plane.name}>
              <StreetTree x={x + (treeFirst ? 62 : 96)} base={ROW_GROUND + 2} />
              <StreetLamp x={x + (treeFirst ? 96 : 60)} base={ROW_GROUND + 2} />
              <House plane={plane} x={x} base={ROW_GROUND} selected={plane.name === selectedName} dim={dim(plane)} />
            </Fragment>
          );
        })}
      </svg>
      <div className="campus-fx-layer" aria-hidden="true">
        <StreetWalkers seed={name} count={1} y={ROW_GROUND + 5} viewHeight={ROW_HEIGHT} scale={0.34} />
      </div>
    </div>
  );
});

function MiniPlant({ plant, onSelect }) {
  const { hot, load } = plantHeat(plant);
  const label = `Power plant ${plant.name}: ${plant.node_count || 0} servers, load ${Math.round(load * 100)}%` +
    `${Number(plant.hot_nodes) ? `, ${plant.hot_nodes} hot` : ""}${Number(plant.offline_nodes) ? `, ${plant.offline_nodes} offline` : ""}`;
  return (
    <button type="button" className={`campus-mini-plant ${plantTone(plant)}`} aria-label={label} title={label} onClick={() => onSelect(`plant:${plant.name}`)}>
      <span className="campus-mini-plant-art" aria-hidden="true">
        <svg viewBox="0 0 24 44" focusable="false">
          <path className="campus-cooler" d={coolerPath(12, 42, 19, 28)} />
        </svg>
        <SteamPuff cx={12} cy={8} r={2.5 + load * 5} viewWidth={24} viewHeight={44} hot={hot} still />
        <SteamPuff cx={15} cy={5} r={1.8 + load * 3.5} viewWidth={24} viewHeight={44} hot={hot} still />
      </span>
      <span className="campus-mini-plant-name">{plant.name}</span>
    </button>
  );
}

function usePlants(district, plantsByName) {
  return useMemo(
    () => sortPlants((district.plants || []).map((name) => plantsByName[name]).filter(Boolean)),
    [district, plantsByName],
  );
}

const AvenueRow = memo(function AvenueRow({ district, planes, plantsByName, href, selectedName, matches, onSelect }) {
  const plants = usePlants(district, plantsByName);
  const lamps = districtLamps(district);
  const shownPlants = plants.slice(0, ROW_PLANTS);
  const hiddenPlants = plants.length - shownPlants.length;
  const hot = plants.some((plant) => plantHeat(plant).hot);
  return (
    <li className="campus-avenue">
      <Link className="campus-avenue-plate" to={href} aria-label={`District ${district.name}: ${district.planes} planes, ${lampText(lamps)}`}>
        <strong>{district.name}</strong>
        <span className="campus-avenue-meta">{district.planes} planes · {compactCount(district.agents)} agents</span>
        <DistrictLamps lamps={lamps} />
      </Link>
      <div className="campus-avenue-plants" role="group" aria-label={`Power plants of ${district.name}`}>
        {shownPlants.map((plant) => <MiniPlant key={plant.name} plant={plant} onSelect={onSelect} />)}
        {hiddenPlants > 0 ? <span className="campus-avenue-more">+{hiddenPlants}</span> : null}
      </div>
      <div className={`campus-avenue-street${hot ? " is-hot" : ""}`}>
        <AvenueScene
          name={district.name}
          planes={planes}
          selectedName={selectedName}
          matches={matches}
          label={`${district.name}: ${planes.length} buildings. Select a building to open the plane; use Plain view for a keyboard list.`}
        />
      </div>
    </li>
  );
});

function AvenueCard({ district, planes, plantsByName, href }) {
  const plants = usePlants(district, plantsByName);
  const lamps = districtLamps(district);
  return (
    <li>
      <Link className="campus-avenue-card" to={href} aria-label={`District ${district.name}: ${district.planes} planes, ${lampText(lamps)}`}>
        <span className="campus-avenue-card-head">
          <strong>{district.name}</strong>
          <DistrictLamps lamps={lamps} />
        </span>
        <AvenueScene name={district.name} planes={planes} decorative />
        <span className="campus-avenue-meta">
          {district.planes} planes · {compactCount(district.agents)} agents · {Math.round(workingShare(district) * 100)}% work
          {plants.map((plant) => <span key={plant.name} className="campus-nowrap"> · {plant.name}</span>)}
        </span>
      </Link>
    </li>
  );
}

// The site as avenues: one street for each district, one skyline building
// for each plane and a house for each front plane. On a narrow screen each
// district is a card.
export function CampusAvenues({ rows, plantsByName, hrefFor, selectedName, matches, onSelect, compact }) {
  if (rows.length === 0) return <p className="campus-empty">The campus has no planes.</p>;
  if (compact) {
    return (
      <ul className="campus-avenue-cards" aria-label="Districts">
        {rows.map(({ district, planes }) => (
          <AvenueCard key={district.name} district={district} planes={planes} plantsByName={plantsByName} href={hrefFor(district.name)} />
        ))}
      </ul>
    );
  }
  return (
    <ul className="campus-avenues" aria-label="Avenues">
      {rows.map(({ district, planes }) => (
        <AvenueRow
          key={district.name}
          district={district}
          planes={planes}
          plantsByName={plantsByName}
          href={hrefFor(district.name)}
          selectedName={planes.some((plane) => plane.name === selectedName) ? selectedName : ""}
          matches={matches}
          onSelect={onSelect}
        />
      ))}
    </ul>
  );
}
