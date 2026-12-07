import { annunciatorLamps } from "../../campus.js";

// The lamps of the site or the district. A lamp sets the filter of the list.
export function CampusAnnunciator({ totals, query, onFilter }) {
  return (
    <ul className="annunciator campus-annunciator" aria-label="Annunciator">
      {annunciatorLamps(totals).map((lamp) => (
        <li key={lamp.key}>
          <button
            type="button"
            className={`annunciator-window ${lamp.count > 0 ? lamp.tone : ""}`}
            aria-pressed={query === lamp.filter}
            onClick={() => onFilter(query === lamp.filter ? "" : lamp.filter)}
          >
            <span className="campus-lamp-count">{lamp.count}</span>
            <small>{lamp.label}</small>
          </button>
        </li>
      ))}
    </ul>
  );
}
