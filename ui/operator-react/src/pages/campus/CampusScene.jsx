import { useLayoutEffect, useMemo, useRef, useState } from "react";
import { STATUS_LABELS, compactCount, workingShare } from "../../campus.js";
import { CampusAvenues } from "./CampusAvenues.jsx";
import { CampusDistrictStreet } from "./CampusDistrictStreet.jsx";
import { uiZoom } from "../../uiScale.js";

// Below this width the site shows district cards and a district shows the list.
const COMPACT_WIDTH = 640;
const HOVER_WIDTH = 240;

function useWidth(ref) {
  const [width, setWidth] = useState(0);
  // Measure before the first paint, so the first frame has the right layout.
  useLayoutEffect(() => {
    const element = ref.current;
    if (!element) return undefined;
    const measure = () => setWidth(element.clientWidth);
    measure();
    const observer = typeof ResizeObserver === "function" ? new ResizeObserver(measure) : null;
    observer?.observe(element);
    return () => observer?.disconnect();
  }, [ref]);
  return width;
}

function HoverCard({ plane, x, y, width }) {
  const left = Math.max(4, Math.min(x + 14, width - HOVER_WIDTH - 4));
  const needs = Number(plane.needs) || 0;
  return (
    <div className="campus-hover-card" style={{ left, top: y + 16 }} aria-hidden="true">
      <strong>{plane.name}</strong>
      <span>{plane.district} · {STATUS_LABELS[plane.status] || plane.status}</span>
      <span>
        {plane.office ? `${compactCount(plane.office.agents)} agents · ${Math.round(workingShare(plane.office) * 100)}% work` : "no office"}
        {needs ? ` · ${needs} need me` : ""}
      </span>
      {plane.plants?.length ? <span>Power {plane.plants.join(", ")}</span> : null}
    </div>
  );
}

function Legend({ district }) {
  return (
    <p className="campus-legend">
      <span>height = agents (log)</span>
      <span><i className="is-lit" />lit = working share</span>
      <span><i className="is-needs" />needs me</span>
      <span><i className="is-slow" />slow, updating, starting</span>
      <span><i className="is-alarm" />alarm</span>
      <span><i className="is-stopped" />stopped</span>
      {district ? (
        <span>
          server load <i className="is-server-idle" /><i className="is-server-light" /><i className="is-server-busy" />
          <i className="is-server-full" /> · <i className="is-alarm" />hot · <i className="is-offline" />offline
        </span>
      ) : null}
    </p>
  );
}

// The center of the campus: the view switch, and the avenues of the site,
// the street of a district or the plain list.
export function CampusScene({
  view,
  onView,
  street,
  onStreet,
  query,
  onClearFilter,
  matches,
  total,
  district,
  districtEntry,
  districtPlanes,
  districtPlants,
  rows,
  plantsByName,
  planesByName,
  hrefFor,
  selection,
  onSelect,
  plain,
}) {
  const sceneRef = useRef(null);
  const cityRef = useRef(null);
  const width = useWidth(sceneRef);
  const [hover, setHover] = useState(null);
  const compact = width > 0 && width < COMPACT_WIDTH;
  const showPlain = view === "plain" || Boolean(district && compact);
  const selectedName = selection?.kind === "plane" ? selection.name : "";

  // The city does not draw again when only the hover card moves.
  const city = useMemo(() => {
    if (showPlain) return null;
    if (district) {
      return districtEntry ? (
        <CampusDistrictStreet
          district={districtEntry}
          planes={districtPlanes}
          plants={districtPlants}
          order={street}
          selection={selection}
          matches={matches}
          onSelect={onSelect}
        />
      ) : null;
    }
    return (
      <CampusAvenues
        rows={rows}
        plantsByName={plantsByName}
        hrefFor={hrefFor}
        selectedName={selectedName}
        matches={matches}
        onSelect={onSelect}
        compact={compact}
      />
    );
  }, [showPlain, district, districtEntry, districtPlanes, districtPlants, street, selection, selectedName, matches, onSelect, rows, plantsByName, hrefFor, compact]);

  const planeAt = (target) => target?.closest?.("[data-plane]") || null;
  const onPointerMove = (event) => {
    const element = planeAt(event.target);
    if (!element || event.pointerType === "touch") {
      if (hover) setHover(null);
      return;
    }
    // The pointer and the box are in screen pixels; the card is placed in CSS pixels.
    const box = cityRef.current.getBoundingClientRect();
    const zoom = uiZoom();
    setHover({ name: element.dataset.plane, x: (event.clientX - box.left) / zoom, y: (event.clientY - box.top) / zoom });
  };
  const onClick = (event) => {
    const element = planeAt(event.target);
    // Towers handle their own click and keys; a district card is a link.
    if (!element || element.closest("a, [role='button']")) return;
    onSelect(`plane:${element.dataset.plane}`);
  };
  const hoverPlane = hover ? planesByName[hover.name] : null;

  return (
    <div className="campus-scene" ref={sceneRef}>
      <div className="campus-scene-bar">
        <div className="campus-order" role="group" aria-label="View">
          <button type="button" aria-pressed={view === "avenues"} onClick={() => onView("avenues")}>Avenues</button>
          <button type="button" aria-pressed={view === "plain"} onClick={() => onView("plain")}>Plain view</button>
        </div>
        {view === "avenues" ? (
          <div className="campus-order" role="group" aria-label="Order of the buildings">
            <button type="button" aria-pressed={street === "stable"} onClick={() => onStreet("stable")}>Stable order</button>
            <button type="button" aria-pressed={street === "needs"} onClick={() => onStreet("needs")}>Needs first</button>
          </div>
        ) : null}
        {view === "avenues" && query && matches ? (
          <span className="campus-filter-chip" role="status">
            Filter <code>{query}</code> · {matches.size} of {total} planes
            <button type="button" className="campus-link" onClick={onClearFilter}>Clear</button>
          </span>
        ) : null}
      </div>
      {view === "avenues" && showPlain ? <p className="campus-muted">On a small screen a district is a list.</p> : null}
      {showPlain ? (
        plain
      ) : (
        <section
          className="campus-city panel"
          aria-labelledby="campus-city-title"
          ref={cityRef}
          onPointerMove={onPointerMove}
          onPointerLeave={() => setHover(null)}
          onClick={onClick}
        >
          <h3 id="campus-city-title" className="campus-city-title">{district ? `Street of ${district}` : "Avenues"}</h3>
          {city}
          {compact ? null : <Legend district={Boolean(district)} />}
          {hoverPlane ? <HoverCard plane={hoverPlane} x={hover.x} y={hover.y} width={cityRef.current?.clientWidth || 0} /> : null}
        </section>
      )}
    </div>
  );
}
