import { describe, expect, it } from "vitest";
import { applyUiZoom, uiZoom, uiZoomFor } from "./uiScale.js";

describe("uiZoomFor", () => {
  it("keeps zoom 1 up to the design screen", () => {
    expect(uiZoomFor(1280, 720)).toBe(1);
    expect(uiZoomFor(1920, 1080)).toBe(1);
    expect(uiZoomFor(1920, 1200)).toBe(1);
    expect(uiZoomFor(390, 844)).toBe(1);
  });

  it("magnifies a larger screen by its smaller ratio, rounded down", () => {
    expect(uiZoomFor(2560, 1440)).toBe(1.33);
    expect(uiZoomFor(3840, 2160)).toBe(2);
    expect(uiZoomFor(3440, 1440)).toBe(1.33);
    expect(uiZoomFor(2560, 1080)).toBe(1);
  });

  it("stops at the largest zoom and ignores a bad size", () => {
    expect(uiZoomFor(7680, 4320)).toBe(2);
    expect(uiZoomFor(0, 0)).toBe(1);
    expect(uiZoomFor(Number.NaN, 1080)).toBe(1);
  });
});

describe("applyUiZoom", () => {
  function fakeWindow(width, height) {
    const properties = {};
    const style = { zoom: "", setProperty: (name, value) => { properties[name] = value; } };
    return { innerWidth: width, innerHeight: height, document: { documentElement: { style } }, style, properties };
  }

  it("sets the zoom and the zoom variable on the root element", () => {
    const win = fakeWindow(2560, 1440);
    expect(applyUiZoom(win)).toBe(1.33);
    expect(win.style.zoom).toBe("1.33");
    expect(win.properties["--ui-zoom"]).toBe("1.33");
    expect(uiZoom()).toBe(1.33);
  });

  it("clears the zoom on a small screen", () => {
    const win = fakeWindow(1366, 768);
    win.style.zoom = "1.5";
    expect(applyUiZoom(win)).toBe(1);
    expect(win.style.zoom).toBe("");
    expect(win.properties["--ui-zoom"]).toBe("1");
    expect(uiZoom()).toBe(1);
  });
});
