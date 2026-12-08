// The operator UI is drawn for a screen of 1920 × 1080 CSS pixels. A larger
// screen shows the same layout magnified with CSS zoom on the root element, so
// text, controls and scenes keep their size relative to the screen. A smaller
// screen keeps zoom 1 and uses the responsive layout.
//
// Under zoom, viewport units and pointer coordinates are in screen pixels, while
// CSS lengths are multiplied by the zoom. The CSS uses var(--vh), var(--dvh) and
// var(--vw) in place of vh, dvh and vw; code that turns a pointer position into
// a CSS length divides it by uiZoom().

export const DESIGN_WIDTH = 1920;
export const DESIGN_HEIGHT = 1080;
export const MAX_UI_ZOOM = 2;

let current = 1;

export function uiZoomFor(width, height) {
  const ratio = Math.min(width / DESIGN_WIDTH, height / DESIGN_HEIGHT);
  if (!(ratio > 1)) return 1;
  // Round down, so that the layout is never narrower than the design width.
  return Math.floor(Math.min(ratio, MAX_UI_ZOOM) * 100) / 100;
}

export function uiZoom() {
  return current;
}

export function applyUiZoom(win = window) {
  const zoom = uiZoomFor(win.innerWidth, win.innerHeight);
  current = zoom;
  const root = win.document.documentElement;
  root.style.zoom = zoom === 1 ? "" : String(zoom);
  root.style.setProperty("--ui-zoom", String(zoom));
  return zoom;
}

export function startUiZoom(win = window) {
  applyUiZoom(win);
  const onResize = () => applyUiZoom(win);
  win.addEventListener("resize", onResize);
  return () => win.removeEventListener("resize", onResize);
}
