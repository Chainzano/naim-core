import { memo, useMemo } from "react";
import { Link } from "react-router";
import { compactCount, workingShare } from "../../campus.js";
import { districtLamps, plantTone, sortPlants } from "../../campusCity.js";
import { Building, coolerPath, DistrictLamps, lampText } from "./CampusCityParts.jsx";

const SKY_HEIGHT = 64;
const SKY_BASE = 58;
const UNIT = 4;
const ROW_PLANTS = 4;

// The skyline of all planes of a district. preserveAspectRatio="none" lets
// the street fill the width; a building is one unit of 4.
function Skyline({ planes, selectedName, matches, label, decorative = false }) {
  const width = Math.max(1, planes.length) * UNIT;
  return (
    <svg
      className="campus-skyline"
      viewBox={`0 0 ${width} ${SKY_HEIGHT}`}
      preserveAspectRatio="none"
      {...(decorative ? { "aria-hidden": "true", focusable: "false" } : { role: "img", "aria-label": label })}
    >
      <rect className="campus-sky" width={width} height={SKY_BASE} />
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
          dim={matches ? !matches.has(plane.name) : false}
        />
      ))}
      <rect className="campus-ground" y={SKY_BASE} width={width} height={SKY_HEIGHT - SKY_BASE} />
    </svg>
  );
}

function MiniPlant({ plant, onSelect }) {
  const hot = Number(plant.hot_nodes) > 0 || Number(plant.offline_nodes) > 0;
  const load = (Number(plant.load_pct) || 0) / 100;
  const label = `Power plant ${plant.name}: ${plant.node_count || 0} servers, load ${Math.round(load * 100)}%` +
    `${Number(plant.hot_nodes) ? `, ${plant.hot_nodes} hot` : ""}${Number(plant.offline_nodes) ? `, ${plant.offline_nodes} offline` : ""}`;
  return (
    <button type="button" className={`campus-mini-plant ${plantTone(plant)}`} aria-label={label} title={label} onClick={() => onSelect(`plant:${plant.name}`)}>
      <svg viewBox="0 0 24 44" aria-hidden="true" focusable="false">
        <circle className={`campus-steam${hot ? " is-hot" : ""}`} cx="12" cy="8" r={(2.5 + load * 5).toFixed(1)} />
        <path className="campus-cooler" d={coolerPath(12, 42, 19, 28)} />
      </svg>
      <span>{plant.name}</span>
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
  const hot = plants.some((plant) => Number(plant.hot_nodes) > 0 || Number(plant.offline_nodes) > 0);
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
        <Skyline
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
        <Skyline planes={planes} decorative />
        <span className="campus-avenue-meta">
          {district.planes} planes · {compactCount(district.agents)} agents · {Math.round(workingShare(district) * 100)}% work
          {plants.map((plant) => <span key={plant.name} className="campus-nowrap"> · {plant.name}</span>)}
        </span>
      </Link>
    </li>
  );
}

// The site as avenues: one street for each district, one building for each
// plane. On a narrow screen each district is a card.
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
