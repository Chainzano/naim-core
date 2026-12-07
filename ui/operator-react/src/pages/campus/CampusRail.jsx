import { Link } from "react-router";
import { compactCount, statusTone, worstStatus } from "../../campus.js";
import { plantTone, sortDistricts, sortPlants } from "../../campusCity.js";
import { statusDot } from "../../components/common.jsx";

// Districts and plants of the site. The worst district comes first.
export function CampusRail({ districts, plants, district, totals, selection, hrefFor, onSelect }) {
  const sortedDistricts = sortDistricts(districts);
  const shownPlants = district ? plants.filter((plant) => (plant.districts || []).includes(district)) : plants;
  const sortedPlants = sortPlants(shownPlants);
  return (
    <aside className="campus-rail panel" aria-label="Districts and plants">
      <div className="section-label">Districts</div>
      <ul className="campus-rail-list">
        <li>
          <Link to={hrefFor("")} className={`campus-rail-item ${district ? "" : "is-active"}`} aria-current={district ? undefined : "page"}>
            <span className="campus-rail-name">All districts</span>
            <span className="campus-rail-count">{totals.planes || 0}</span>
          </Link>
        </li>
        {sortedDistricts.map((item) => (
          <li key={item.name}>
            <Link
              to={hrefFor(item.name)}
              className={`campus-rail-item ${district === item.name ? "is-active" : ""}`}
              aria-current={district === item.name ? "page" : undefined}
            >
              {statusDot(statusTone(worstStatus(item.statuses)))}
              <span className="campus-rail-name">{item.name}</span>
              {Number(item.needs) > 0 ? <span className="campus-needs-badge" title="Needs me">{item.needs}</span> : null}
              <span className="campus-rail-count">{item.planes}</span>
            </Link>
          </li>
        ))}
      </ul>
      <div className="section-label">Plants{district ? ` of ${district}` : ""}</div>
      <ul className="campus-rail-list">
        {sortedPlants.map((plant) => (
          <li key={plant.name}>
            <button
              type="button"
              className={`campus-rail-item ${selection?.kind === "plant" && selection.name === plant.name ? "is-active" : ""}`}
              aria-pressed={selection?.kind === "plant" && selection.name === plant.name}
              onClick={() => onSelect(`plant:${plant.name}`)}
            >
              {statusDot(plantTone(plant))}
              <span className="campus-rail-name">{plant.name}</span>
              <span className="campus-rail-count" title={`${plant.node_count} nodes, ${plant.gpu_count} GPUs`}>
                {compactCount(plant.node_count)} srv
              </span>
            </button>
          </li>
        ))}
        {sortedPlants.length === 0 ? <li className="campus-rail-empty">No plants</li> : null}
      </ul>
    </aside>
  );
}
