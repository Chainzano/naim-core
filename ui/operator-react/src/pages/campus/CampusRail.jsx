import { Link } from "react-router";
import { campusPagePath, compactCount, statusRank, statusTone, worstStatus } from "../../campus.js";
import { statusDot } from "../../components/common.jsx";

function plantTone(plant) {
  if (Number(plant.offline_nodes) > 0) return "is-critical";
  if (Number(plant.hot_nodes) > 0) return "is-warning";
  return Number(plant.node_count) > 0 ? "is-healthy" : "is-booting";
}

// Districts and plants of the site. The worst district comes first.
export function CampusRail({ districts, plants, district, totals, selection, onSelect }) {
  const sortedDistricts = [...districts].sort(
    (left, right) =>
      statusRank(worstStatus(left.statuses)) - statusRank(worstStatus(right.statuses)) ||
      left.name.localeCompare(right.name),
  );
  const shownPlants = district ? plants.filter((plant) => (plant.districts || []).includes(district)) : plants;
  const sortedPlants = [...shownPlants].sort(
    (left, right) =>
      (Number(right.offline_nodes) || 0) - (Number(left.offline_nodes) || 0) ||
      (Number(right.hot_nodes) || 0) - (Number(left.hot_nodes) || 0) ||
      left.name.localeCompare(right.name),
  );
  return (
    <aside className="campus-rail panel" aria-label="Districts and plants">
      <div className="section-label">Districts</div>
      <ul className="campus-rail-list">
        <li>
          <Link to={campusPagePath()} className={`campus-rail-item ${district ? "" : "is-active"}`} aria-current={district ? undefined : "page"}>
            <span className="campus-rail-name">All districts</span>
            <span className="campus-rail-count">{totals.planes || 0}</span>
          </Link>
        </li>
        {sortedDistricts.map((item) => (
          <li key={item.name}>
            <Link
              to={campusPagePath(item.name)}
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
