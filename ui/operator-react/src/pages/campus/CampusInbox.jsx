import { Link } from "react-router";
import { planePagePath } from "../../app/routes.js";
import { campusPagePath, inboxGroups } from "../../campus.js";

const PLANES_PER_GROUP = 6;

// Permits and questions of the offices, one card for each district.
export function CampusInbox({ planes, total, onSelect, onClose }) {
  const groups = inboxGroups(planes);
  return (
    <aside className="campus-inspector campus-inbox panel" aria-labelledby="campus-inbox-title">
      <div className="campus-plate">
        <span className="section-label">Grouped</span>
        <h3 id="campus-inbox-title">Needs me · {total}</h3>
        <button type="button" className="ghost-button" onClick={onClose}>Close</button>
      </div>
      <p className="campus-muted">One card for each district. Open an office to sign a permit or to answer a question.</p>
      {groups.length === 0 ? <p className="campus-muted">Nothing needs you now.</p> : null}
      {groups.map((group) => (
        <section key={group.district} className="campus-inbox-group" aria-label={`${group.district}: ${group.needs} items`}>
          <div className="campus-inbox-head">
            <strong>{group.district}</strong>
            <span>{group.approvals} permits · {group.questions} questions · {group.planes.length} planes</span>
          </div>
          <ul>
            {group.planes.slice(0, PLANES_PER_GROUP).map((plane) => (
              <li key={plane.name}>
                <button type="button" className="campus-link" onClick={() => onSelect(`plane:${plane.name}`)}>{plane.name}</button>
                <span className="campus-muted">
                  {plane.office?.pending_approvals || 0} permits, {plane.office?.open_questions || 0} questions
                </span>
                <Link to={`${planePagePath(plane.name)}?tab=office`}>Open office</Link>
              </li>
            ))}
          </ul>
          {group.planes.length > PLANES_PER_GROUP ? (
            <Link to={`${campusPagePath(group.district)}?q=needs`}>Show all {group.planes.length} planes</Link>
          ) : null}
        </section>
      ))}
    </aside>
  );
}
