import { useCallback, useEffect, useMemo, useRef } from "react";
import { Link, useParams, useSearchParams } from "react-router";
import { useOperator } from "../app/OperatorContext.jsx";
import { useCampus } from "../app/useCampus.js";
import { campusPagePath, compactCount, filterPlanes, parseFilter, parseSelection, sortPlanes } from "../campus.js";
import { groupByDistrict, sortDistricts, streetPlanes } from "../campusCity.js";
import { CampusAnnunciator } from "./campus/CampusAnnunciator.jsx";
import { CampusInbox } from "./campus/CampusInbox.jsx";
import { CampusInspector } from "./campus/CampusInspector.jsx";
import { CampusOrderDesk } from "./campus/CampusOrderDesk.jsx";
import { CampusPlainView } from "./campus/CampusPlainView.jsx";
import { CampusRail } from "./campus/CampusRail.jsx";
import { CampusScene } from "./campus/CampusScene.jsx";
import "../campus.css";

function sum(items, key) {
  return items.reduce((total, item) => total + (Number(item?.[key]) || 0), 0);
}

// The lamps of a district come from its entry and from its plants.
function districtTotals(entry, plants) {
  return {
    statuses: entry.statuses || {},
    needs: entry.needs || 0,
    hot_nodes: sum(plants, "hot_nodes"),
    offline_nodes: sum(plants, "offline_nodes"),
  };
}

// Query keys that a link to another district keeps.
const KEPT_KEYS = ["view", "street", "q", "order"];

// Below this width the inspector is under the plane list.
const SINGLE_COLUMN_QUERY = "(max-width: 860px)";

// The campus: the site or one district with its annunciator, the avenues or
// the street of the district (or the plain list with the rail), the inspector
// or the inbox, and the order desk.

export function CampusPage() {
  const { lastEventName } = useOperator();
  const { district: districtParam = "" } = useParams();
  const [searchParams, setSearchParams] = useSearchParams();
  const { campus, error } = useCampus(lastEventName);

  const district = districtParam;
  const query = searchParams.get("q") || "";
  const order = searchParams.get("order") === "name" ? "name" : "worst";
  const selectKey = searchParams.get("select") || "";
  // One object for one selection, so the drawn city is not made again.
  const selection = useMemo(() => parseSelection(selectKey), [selectKey]);
  const inboxOpen = searchParams.get("panel") === "inbox";
  const view = searchParams.get("view") === "plain" ? "plain" : "avenues";
  const street = searchParams.get("street") === "needs" ? "needs" : "stable";
  const kept = new URLSearchParams();
  for (const key of KEPT_KEYS) if (searchParams.get(key)) kept.set(key, searchParams.get(key));
  const keptSearch = kept.toString() ? `?${kept}` : "";
  const hrefFor = useCallback((name) => `${campusPagePath(name)}${keptSearch}`, [keptSearch]);
  const bodyRef = useRef(null);
  const revealRef = useRef(false);

  const updateParams = (changes) => {
    const next = new URLSearchParams(searchParams);
    for (const [key, value] of Object.entries(changes)) {
      if (value) next.set(key, value);
      else next.delete(key);
    }
    setSearchParams(next, { replace: true });
  };
  // A change of the inspector content that the operator asked for. On a
  // narrow screen the inspector is under the list, so it comes into view.
  const reveal = (changes) => {
    revealRef.current = true;
    updateParams(changes);
  };
  // A stable select handler, so the drawn city is not made again on each render.
  const revealLatest = useRef(reveal);
  revealLatest.current = reveal;
  const selectInScene = useCallback((value) => revealLatest.current({ select: value, panel: "" }), []);

  useEffect(() => {
    if (!revealRef.current) return;
    revealRef.current = false;
    if (!window.matchMedia?.(SINGLE_COLUMN_QUERY).matches) return;
    const reduceMotion = window.matchMedia?.("(prefers-reduced-motion: reduce)").matches;
    bodyRef.current
      ?.querySelector(".campus-inspector")
      ?.scrollIntoView({ block: "start", behavior: reduceMotion ? "auto" : "smooth" });
  }, [selectKey, inboxOpen]);

  const planes = useMemo(() => Object.values(campus.planes), [campus.planes]);
  const districtPlanes = useMemo(
    () => (district ? planes.filter((plane) => plane.district === district) : planes),
    [planes, district],
  );
  const shown = useMemo(() => {
    const filter = parseFilter(query);
    if (district) filter.district = district;
    return sortPlanes(filterPlanes(planes, filter), order);
  }, [planes, query, order, district]);

  const rows = useMemo(() => {
    const groups = groupByDistrict(planes);
    return sortDistricts(Object.values(campus.districts), street === "needs" ? "worst" : "stable").map((entry) => ({
      district: entry,
      planes: streetPlanes(groups.get(entry.name) || [], street),
    }));
  }, [planes, campus.districts, street]);
  const streetOfDistrict = useMemo(() => streetPlanes(districtPlanes, street), [districtPlanes, street]);
  const matches = useMemo(
    () => (query ? new Set(filterPlanes(districtPlanes, parseFilter(query)).map((plane) => plane.name)) : null),
    [districtPlanes, query],
  );

  const districtEntry = district ? campus.districts[district] : null;
  const districtPlants = districtEntry ? (districtEntry.plants || []).map((name) => campus.plants[name]).filter(Boolean) : [];
  const totals = districtEntry ? districtTotals(districtEntry, districtPlants) : campus.totals;
  const needs = districtEntry ? districtEntry.needs || 0 : campus.totals.needs || 0;
  const selectedPlane = selection?.kind === "plane" ? campus.planes[selection.name] : null;
  const scope = districtEntry || (district ? null : campus.totals);

  return (
    <section className="campus-page" aria-labelledby="campus-title">
      <header className="campus-bar">
        <nav className="campus-crumbs" aria-label="Breadcrumbs">
          <ol>
            <li><Link to={hrefFor("")} aria-current={district || selection ? undefined : "page"}>Campus</Link></li>
            {district ? (
              <li><Link to={hrefFor(district)} aria-current={selection ? undefined : "page"}>{district}</Link></li>
            ) : null}
            {selection ? <li aria-current="page">{selection.kind} {selection.name}</li> : null}
          </ol>
        </nav>
        <h2 id="campus-title" className="campus-title">
          {district ? `District ${district}` : "Site"}
          {scope && campus.loaded ? (
            <span className="campus-title-meta">
              {" · "}{(districtEntry ? districtEntry.planes : campus.totals.planes) || 0} planes
              {" · "}{compactCount(scope.agents)} agents
              {districtEntry ? ` · ${districtPlants.length} plants` : ` · ${campus.totals.nodes || 0} servers`}
            </span>
          ) : null}
        </h2>
        <button
          type="button"
          className={`campus-inbox-button ${needs > 0 ? "is-lit" : ""}`}
          aria-pressed={inboxOpen}
          onClick={() => (inboxOpen ? updateParams({ panel: "" }) : reveal({ panel: "inbox" }))}
        >
          Needs me <strong>{needs}</strong>
        </button>
      </header>
      {error ? <div className="error-banner" role="alert">{error}</div> : null}
      {!campus.loaded && !error ? <div className="panel campus-loading" role="status">Loading the campus…</div> : null}
      {campus.loaded && district && !districtEntry ? (
        <div className="error-banner" role="alert">District {district} has no planes now.</div>
      ) : null}
      {campus.loaded ? (
        <>
          <CampusAnnunciator totals={totals} query={query} onFilter={(value) => updateParams({ q: value })} />
          <div className={`campus-body${view === "plain" ? "" : " is-city"}`} ref={bodyRef}>
            {view === "plain" ? (
              <CampusRail
                districts={Object.values(campus.districts)}
                plants={Object.values(campus.plants)}
                district={district}
                totals={campus.totals}
                selection={selection}
                hrefFor={hrefFor}
                onSelect={(value) => reveal({ select: value, panel: "" })}
              />
            ) : null}
            <CampusScene
              view={view}
              onView={(value) => updateParams({ view: value === "plain" ? "plain" : "" })}
              street={street}
              onStreet={(value) => updateParams({ street: value === "needs" ? "needs" : "" })}
              query={query}
              onClearFilter={() => updateParams({ q: "" })}
              matches={matches}
              total={districtPlanes.length}
              district={district}
              districtEntry={districtEntry}
              districtPlanes={streetOfDistrict}
              districtPlants={districtPlants}
              rows={rows}
              plantsByName={campus.plants}
              planesByName={campus.planes}
              hrefFor={hrefFor}
              selection={selection}
              onSelect={selectInScene}
              plain={
                <CampusPlainView
                  planes={shown}
                  total={districtPlanes.length}
                  query={query}
                  onQuery={(value) => updateParams({ q: value })}
                  order={order}
                  onOrder={(value) => updateParams({ order: value === "name" ? "name" : "" })}
                  selectedName={selectedPlane?.name || ""}
                  onSelect={(value) => reveal({ select: value, panel: "" })}
                />
              }
            />
            {inboxOpen ? (
              <CampusInbox
                planes={districtPlanes}
                district={district}
                total={needs}
                onSelect={(value) => reveal({ select: value, panel: "" })}
                onClose={() => updateParams({ panel: "" })}
              />
            ) : (
              <CampusInspector
                campus={campus}
                district={district}
                selection={selection}
                planes={districtPlanes}
                hrefFor={hrefFor}
                onSelect={(value) => reveal({ select: value })}
                onFilter={(value) => updateParams({ q: value })}
              />
            )}
          </div>
          <CampusOrderDesk
            plane={selectedPlane}
            district={district}
            districtPlanes={districtPlanes}
            filterPlanes={query ? shown : null}
          />
        </>
      ) : null}
    </section>
  );
}
