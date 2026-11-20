import { NavLink } from "react-router";
import { pagePath } from "./app/routes.js";

export default function OperatorNavigation({ items, selectedPage, collapsed, onToggle, Icon }) {
  const toggleLabel = collapsed ? "Expand navigation" : "Collapse navigation";
  return <aside className="panel side-menu" aria-label="Navigation panel">
    <div className="side-menu-header">
      <span className="section-label">Navigation</span>
      <button type="button" className="icon-button navigation-toggle" aria-label={toggleLabel}
        title={toggleLabel} aria-expanded={!collapsed} aria-controls="operator-section-list" onClick={onToggle}>
        <Icon kind={collapsed ? "navigation-expand" : "navigation-collapse"} />
      </button>
    </div>
    <nav className="side-menu-list" id="operator-section-list" aria-label="Operator sections">
      {items.map((item) => <NavLink key={item.key} to={pagePath(item.key)}
        className={`side-menu-item ${selectedPage === item.key ? "is-active" : ""}`}
        aria-label={item.label} aria-description={item.meta}
        aria-current={selectedPage === item.key ? "page" : undefined}
        title={collapsed ? `${item.label} · ${item.meta}` : undefined}>
        <span className="side-menu-symbol"><Icon kind={item.key} /></span>
        <span className="side-menu-copy"><span className="side-menu-title">{item.label}</span>
          <span className="side-menu-meta">{item.meta}</span></span>
        {item.badge && <span className={`tag ${item.badgeClass || ""}`}>{item.badge}</span>}
      </NavLink>)}
    </nav>
  </aside>;
}
