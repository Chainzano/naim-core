import { useEffect, useLayoutEffect, useRef, useState } from "react";
import { STATUS_LABELS, statusTone, visibleWindow, workingShare } from "../../campus.js";

const ROW_HEIGHT = 44;
const COMPACT_ROW_HEIGHT = 64;
// Widths of the list (not of the window) that change the row layout:
// below NARROW_WIDTH the agents and plants columns go away, below
// COMPACT_WIDTH each row has two lines.
const NARROW_WIDTH = 620;
const COMPACT_WIDTH = 460;

function listLayout(width) {
  if (width < COMPACT_WIDTH) return "is-compact";
  return width < NARROW_WIDTH ? "is-narrow" : "";
}

// The plane list of the campus. It draws only the visible rows, so a site
// with thousands of planes stays fast.
export function CampusPlainView({ planes, total, query, onQuery, order, onOrder, selectedName, onSelect }) {
  const scrollRef = useRef(null);
  const [view, setView] = useState({ top: 0, height: 600, width: 800 });
  const layout = listLayout(view.width);
  const rowHeight = layout === "is-compact" ? COMPACT_ROW_HEIGHT : ROW_HEIGHT;

  // Measure before the first paint, so the row layout fits the list at once.
  useLayoutEffect(() => {
    const element = scrollRef.current;
    if (!element) return undefined;
    const measure = () =>
      setView({ top: element.scrollTop, height: element.clientHeight || 600, width: element.clientWidth || 800 });
    measure();
    const observer = typeof ResizeObserver === "function" ? new ResizeObserver(measure) : null;
    observer?.observe(element);
    return () => observer?.disconnect();
  }, []);

  useEffect(() => {
    if (scrollRef.current) scrollRef.current.scrollTop = 0;
    setView((current) => ({ ...current, top: 0 }));
  }, [query, order]);

  const { first, last } = visibleWindow(view.top, view.height, rowHeight, planes.length);
  return (
    <section className={`campus-plain panel ${layout}`} aria-labelledby="campus-plain-title">
      <div className="campus-plain-head">
        <h3 id="campus-plain-title">Plain view</h3>
        <input
          type="search"
          className="campus-filter"
          aria-label="Filter planes"
          placeholder='Filter: status:alarm district:"DemoApp AI" plant:rack-a needs name'
          value={query}
          onChange={(event) => onQuery(event.target.value)}
        />
        <span className="campus-count" role="status">{planes.length} of {total} planes</span>
        <div className="campus-order" role="group" aria-label="Order of the planes">
          <button type="button" aria-pressed={order === "worst"} onClick={() => onOrder("worst")}>Worst first</button>
          <button type="button" aria-pressed={order === "name"} onClick={() => onOrder("name")}>Stable</button>
        </div>
      </div>
      <div className="campus-row campus-row-head" aria-hidden="true">
        <span>Plane</span><span>District</span><span>Status</span><span>Agents</span>
        <span>Working</span><span>Needs</span><span>Plants</span>
      </div>
      <div
        className="campus-rows"
        ref={scrollRef}
        onScroll={(event) => {
          const top = event.currentTarget.scrollTop;
          setView((current) => ({ ...current, top }));
        }}
      >
        {planes.length === 0 ? (
          <p className="campus-empty">No planes match the filter.</p>
        ) : (
          <ul aria-label="Planes" style={{ height: planes.length * rowHeight }}>
            {planes.slice(first, last).map((plane, index) => {
              const share = workingShare(plane.office);
              return (
                <li key={plane.name} style={{ transform: `translateY(${(first + index) * rowHeight}px)`, height: rowHeight }}>
                  <button
                    type="button"
                    className={`campus-row ${selectedName === plane.name ? "is-selected" : ""}`}
                    aria-pressed={selectedName === plane.name}
                    onClick={() => onSelect(`plane:${plane.name}`)}
                  >
                    <span className="campus-cell-plane">{plane.name}</span>
                    <span className="campus-cell-district">{plane.district}</span>
                    <span><span className={`tag ${statusTone(plane.status)}`}>{STATUS_LABELS[plane.status] || plane.status}</span></span>
                    <span className="campus-cell-number" aria-label={`${plane.office?.agents ?? 0} agents`}>{plane.office ? plane.office.agents : "–"}</span>
                    <span className="campus-meter" aria-label={`${Math.round(share * 100)}% working`}>
                      <span style={{ width: `${Math.round(share * 100)}%` }} />
                    </span>
                    <span className="campus-cell-number">
                      {Number(plane.needs) > 0 ? <span className="campus-needs-badge">{plane.needs}</span> : "–"}
                    </span>
                    <span className="campus-cell-plants">{(plane.plants || []).join(", ") || "–"}</span>
                  </button>
                </li>
              );
            })}
          </ul>
        )}
      </div>
    </section>
  );
}
