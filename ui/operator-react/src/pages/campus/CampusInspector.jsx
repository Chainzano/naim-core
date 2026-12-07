import { Link } from "react-router";
import { planePagePath } from "../../app/routes.js";
import { formatTemperature } from "../../app/format.js";
import {
  STATUS_LABELS,
  STATUS_ORDER,
  campusPagePath,
  compactCount,
  filterToken,
  sortPlanes,
  statusTone,
  workingShare,
} from "../../campus.js";

function Fact({ label, children }) {
  return (
    <div className="campus-fact">
      <dt>{label}</dt>
      <dd>{children}</dd>
    </div>
  );
}

function Card({ label, value, meta }) {
  return (
    <div className="campus-card">
      <span className="section-label">{label}</span>
      <strong>{value}</strong>
      {meta ? <span className="campus-card-meta">{meta}</span> : null}
    </div>
  );
}

function OfficeFacts({ office }) {
  if (!office) return <p className="campus-muted">No office reports for this plane.</p>;
  return (
    <dl className="campus-facts">
      <Fact label="Agents">{office.agents} ({office.working} working, {office.waiting} waiting, {office.idle} idle)</Fact>
      <Fact label="Permits">{office.pending_approvals}</Fact>
      <Fact label="Questions">{office.open_questions}</Fact>
      {office.active_goals !== undefined ? <Fact label="Active goals">{office.active_goals}</Fact> : null}
    </dl>
  );
}

function StatusBars({ statuses = {}, total }) {
  return (
    <ul className="campus-status-bars" aria-label="Planes by status">
      {STATUS_ORDER.filter((status) => Number(statuses[status]) > 0).map((status) => (
        <li key={status}>
          <span className={`tag ${statusTone(status)}`}>{STATUS_LABELS[status]}</span>
          <span className="campus-meter"><span style={{ width: `${Math.round((statuses[status] / Math.max(1, total)) * 100)}%` }} /></span>
          <span className="campus-cell-number">{statuses[status]}</span>
        </li>
      ))}
    </ul>
  );
}

// One cell for each server of the plants: dark when offline, red when hot,
// and a darker blue for a higher GPU load.
function ServerCells({ plants }) {
  const nodes = plants.flatMap((plant) => (plant.nodes || []).map((node) => ({ ...node, plant: plant.name })));
  if (nodes.length === 0) return null;
  return (
    <ul className="campus-cells" aria-label="Servers">
      {nodes.map((node) => {
        const gpus = node.gpus || [];
        const load = gpus.length ? gpus.reduce((sum, gpu) => sum + (Number(gpu.utilization_pct) || 0), 0) / gpus.length : 0;
        const state = node.offline ? "is-offline" : node.hot ? "is-hot" : "";
        const title = `${node.name} (${node.plant}): ${node.offline ? "offline" : node.hot ? "hot" : node.health}, ${gpus.length} GPUs, load ${Math.round(load)}%`;
        return <li key={`${node.plant}/${node.name}`} className={`campus-cell ${state}`} style={{ "--load": load / 100 }} title={title} aria-label={title} />;
      })}
    </ul>
  );
}

function PlaneInspector({ plane, hrefFor, onSelect }) {
  return (
    <>
      <div className="campus-plate">
        <span className="section-label">Plane · {plane.district}</span>
        <h3 id="campus-inspector-title">{plane.name}</h3>
        <span className={`tag ${statusTone(plane.status)}`}>{STATUS_LABELS[plane.status] || plane.status}</span>
      </div>
      {plane.reasons?.length ? (
        <ul className="campus-reasons" aria-label="Causes">
          {plane.reasons.map((reason) => <li key={reason}>{reason.replace(":", ": ")}</li>)}
        </ul>
      ) : null}
      <dl className="campus-facts">
        <Fact label="District"><Link to={hrefFor(plane.district)}>{plane.district}</Link></Fact>
        {plane.parent ? <Fact label="Parent plane"><button type="button" className="campus-link" onClick={() => onSelect(`plane:${plane.parent}`)}>{plane.parent}</button></Fact> : null}
        <Fact label="Plants">
          {(plane.plants || []).length
            ? plane.plants.map((plant) => (
                <button key={plant} type="button" className="campus-link" onClick={() => onSelect(`plant:${plant}`)}>{plant}</button>
              ))
            : "–"}
        </Fact>
        <Fact label="Nodes">{(plane.nodes || []).join(", ") || "–"}</Fact>
        <Fact label="Instances">{plane.instances?.ready ?? 0} ready of {plane.instances?.expected ?? 0} ({plane.instances?.reported ?? 0} reported)</Fact>
        <Fact label="Generation">{plane.applied_generation} applied of {plane.generation}</Fact>
      </dl>
      <div className="section-label">Office</div>
      <OfficeFacts office={plane.office} />
      <div className="campus-actions">
        <Link className="ghost-button" to={planePagePath(plane.name)}>Open plane</Link>
        {plane.office ? <Link className="primary-button" to={`${planePagePath(plane.name)}?tab=office`}>Open office</Link> : null}
      </div>
    </>
  );
}

function PlantInspector({ plant, onFilter }) {
  return (
    <>
      <div className="campus-plate">
        <span className="section-label">Power plant</span>
        <h3 id="campus-inspector-title">{plant.name}</h3>
        <span className={`tag ${plant.offline_nodes > 0 ? "is-critical" : plant.hot_nodes > 0 ? "is-warning" : "is-healthy"}`}>
          {plant.offline_nodes > 0 ? `${plant.offline_nodes} offline` : plant.hot_nodes > 0 ? `${plant.hot_nodes} hot` : "Normal"}
        </span>
      </div>
      <div className="campus-cards">
        <Card label="Servers" value={plant.node_count} meta={`${plant.gpu_count} GPUs`} />
        <Card label="GPU load" value={`${plant.load_pct}%`} meta={`max ${formatTemperature(plant.max_temperature_c)}`} />
      </div>
      <ServerCells plants={[plant]} />
      <dl className="campus-facts">
        <Fact label="Planes">{plant.planes}</Fact>
        <Fact label="Districts">{(plant.districts || []).join(", ") || "–"}</Fact>
      </dl>
      <table className="campus-node-table">
        <caption className="sr-only">Servers of {plant.name}</caption>
        <thead><tr><th scope="col">Server</th><th scope="col">State</th><th scope="col">GPUs</th><th scope="col">Max °C</th></tr></thead>
        <tbody>
          {(plant.nodes || []).map((node) => {
            const temperatures = (node.gpus || []).map((gpu) => gpu.temperature_c).filter((value) => value !== null && value !== undefined);
            return (
              <tr key={node.name}>
                <th scope="row">{node.name}</th>
                <td>{node.offline ? "offline" : node.hot ? "hot" : node.health}{node.availability !== "active" ? ` · ${node.availability}` : ""}</td>
                <td>{(node.gpus || []).length}</td>
                <td>{temperatures.length ? Math.max(...temperatures) : "–"}</td>
              </tr>
            );
          })}
        </tbody>
      </table>
      <div className="campus-actions">
        <button type="button" className="ghost-button" onClick={() => onFilter(filterToken("plant", plant.name))}>Show its planes</button>
      </div>
    </>
  );
}

function DistrictInspector({ district, plants, onFilter }) {
  const share = workingShare(district);
  return (
    <>
      <div className="campus-plate">
        <span className="section-label">District</span>
        <h3 id="campus-inspector-title">{district.name}</h3>
        <span className="tag">{district.planes} planes</span>
      </div>
      <div className="campus-cards">
        <Card label="Agents working" value={compactCount(district.working)} meta={`of ${compactCount(district.agents)} (${Math.round(share * 100)}%)`} />
        <Card label="Needs me" value={district.needs} meta={`${district.pending_approvals} permits, ${district.open_questions} questions`} />
      </div>
      <StatusBars statuses={district.statuses} total={district.planes} />
      <div className="section-label">Plants · one cell is one server</div>
      <ServerCells plants={plants} />
      <div className="campus-actions">
        {district.needs > 0 ? <button type="button" className="ghost-button" onClick={() => onFilter("needs")}>Show planes that need me</button> : null}
      </div>
    </>
  );
}

function SiteInspector({ totals, planes, districts, hrefFor, onSelect }) {
  const problems = sortPlanes(planes.filter((plane) => plane.status === "alarm"), "worst").slice(0, 5);
  return (
    <>
      <div className="campus-plate">
        <span className="section-label">Site</span>
        <h3 id="campus-inspector-title">{totals.planes || 0} planes</h3>
      </div>
      <div className="campus-cards">
        <Card label="Agents working" value={compactCount(totals.working)} meta={`of ${compactCount(totals.agents)}`} />
        <Card label="GPU servers" value={totals.nodes || 0} meta={`${totals.gpus || 0} GPUs, ${totals.offline_nodes || 0} offline`} />
        <Card label="Needs me" value={totals.needs || 0} meta={`${totals.pending_approvals || 0} permits, ${totals.open_questions || 0} questions`} />
        <Card label="Hot servers" value={totals.hot_nodes || 0} meta={`${totals.plants || 0} plants`} />
      </div>
      <div className="section-label">Top problems</div>
      {problems.length ? (
        <ul className="campus-problems">
          {problems.map((plane) => (
            <li key={plane.name}>
              <button type="button" className="campus-problem" onClick={() => onSelect(`plane:${plane.name}`)}>
                <strong>{plane.name}</strong>
                <span>{(plane.reasons || []).join(", ") || STATUS_LABELS[plane.status]}</span>
              </button>
            </li>
          ))}
        </ul>
      ) : (
        <p className="campus-muted">No plane is in alarm.</p>
      )}
      <div className="section-label">Districts</div>
      <table className="campus-node-table">
        <caption className="sr-only">Districts</caption>
        <thead><tr><th scope="col">District</th><th scope="col">Planes</th><th scope="col">Working</th><th scope="col">Needs</th></tr></thead>
        <tbody>
          {districts.map((district) => (
            <tr key={district.name}>
              <th scope="row"><Link to={hrefFor(district.name)}>{district.name}</Link></th>
              <td>{district.planes}</td>
              <td><span className="campus-meter"><span style={{ width: `${Math.round(workingShare(district) * 100)}%` }} /></span></td>
              <td>{district.needs || "–"}</td>
            </tr>
          ))}
        </tbody>
      </table>
    </>
  );
}

// The right panel: the selected plane or plant, else the district or the site.
// hrefFor gives the link of a district with the kept view and filter.
export function CampusInspector({ campus, district, selection, planes, hrefFor = campusPagePath, onSelect, onFilter }) {
  const plane = selection?.kind === "plane" ? campus.planes[selection.name] : null;
  const plant = selection?.kind === "plant" ? campus.plants[selection.name] : null;
  const districtEntry = campus.districts[selection?.kind === "district" ? selection.name : district];
  const districts = Object.values(campus.districts).sort((left, right) => left.name.localeCompare(right.name));
  let content;
  if (plane) {
    content = <PlaneInspector plane={plane} hrefFor={hrefFor} onSelect={onSelect} />;
  } else if (plant) {
    content = <PlantInspector plant={plant} onFilter={onFilter} />;
  } else if (districtEntry) {
    const plants = (districtEntry.plants || []).map((name) => campus.plants[name]).filter(Boolean);
    content = <DistrictInspector district={districtEntry} plants={plants} onFilter={onFilter} />;
  } else {
    content = <SiteInspector totals={campus.totals} planes={planes} districts={districts} hrefFor={hrefFor} onSelect={onSelect} />;
  }
  return (
    <aside className="campus-inspector panel" aria-labelledby="campus-inspector-title">
      {selection && (plane || plant) ? (
        <button type="button" className="campus-link campus-inspector-back" onClick={() => onSelect("")}>
          ← Back to {district || "the site"}
        </button>
      ) : null}
      {content}
    </aside>
  );
}
