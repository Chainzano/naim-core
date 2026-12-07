import { describe, expect, it } from "vitest";
import {
  buildingHeight,
  buildingMark,
  districtLamps,
  foregroundPlanes,
  groupByDistrict,
  litWindows,
  nodeTone,
  plantCells,
  plantTone,
  shortName,
  sortDistricts,
  sortPlants,
  streetPlanes,
  towerFloors,
  walkerCount,
} from "./campusCity.js";

const plane = (name, status = "ok", needs = 0, agents = 10) => ({ name, status, needs, office: { agents }, district: "A" });

describe("campus city", () => {
  it("keeps a stable street order or puts the worst planes first", () => {
    const planes = [plane("c"), plane("a", "slow"), plane("b", "alarm")];
    expect(streetPlanes(planes, "stable").map((item) => item.name)).toEqual(["a", "b", "c"]);
    expect(streetPlanes(planes, "needs").map((item) => item.name)).toEqual(["b", "a", "c"]);
  });

  it("orders districts and plants", () => {
    const districts = [{ name: "b", statuses: { ok: 2 } }, { name: "a", statuses: { ok: 1 } }, { name: "c", statuses: { alarm: 1 } }];
    expect(sortDistricts(districts).map((item) => item.name)).toEqual(["c", "a", "b"]);
    expect(sortDistricts(districts, "stable").map((item) => item.name)).toEqual(["a", "b", "c"]);
    const plants = [{ name: "P-2", hot_nodes: 1 }, { name: "P-1" }, { name: "P-3", offline_nodes: 1 }];
    expect(sortPlants(plants).map((item) => item.name)).toEqual(["P-3", "P-2", "P-1"]);
    expect(plantTone(plants[2])).toBe("is-critical");
    expect(plantTone({ hot_nodes: 2, node_count: 4 })).toBe("is-warning");
  });

  it("groups planes by district", () => {
    const groups = groupByDistrict([{ name: "x", district: "A" }, { name: "y", district: "B" }, { name: "z", district: "A" }]);
    expect(groups.get("A").map((item) => item.name)).toEqual(["x", "z"]);
    expect(groups.get("B")).toHaveLength(1);
  });

  it("gives buildings a log height, a marker and floors", () => {
    expect(buildingHeight(0, 4, 50)).toBe(5);
    expect(buildingHeight(15, 4, 50)).toBe(21);
    expect(buildingHeight(1_000_000, 4, 50)).toBe(50);
    expect(buildingMark(plane("a", "alarm"))).toBe("alarm");
    expect(buildingMark(plane("a", "updating"))).toBe("slow");
    expect(buildingMark(plane("a", "stopped"))).toBe("");
    expect(shortName({ name: "demoapp-ai-chat-1", district: "DemoApp AI" })).toBe("chat-1");
    expect(shortName({ name: "billing", district: "Other" })).toBe("billing");
    expect(shortName({ name: "demoapp-ai-", district: "DemoApp AI" })).toBe("demoapp-ai-");
    expect(towerFloors(0)).toBe(2);
    expect(towerFloors(100_000)).toBe(12);
  });

  it("counts the lamps of a district", () => {
    expect(districtLamps({ statuses: { alarm: 1, slow: 2, starting: 1, stopped: 3, ok: 9 }, needs: 4 })).toEqual({ alarm: 1, slow: 3, needs: 4, stopped: 3 });
  });

  it("puts the planes that need the operator and the largest in front", () => {
    const planes = [plane("a", "ok", 0, 500), plane("b", "alarm"), plane("c", "ok", 2), plane("d", "ok", 0, 5), plane("e", "ok", 0, 90)];
    expect(foregroundPlanes(planes, 4, 8).map((item) => item.name)).toEqual(["a", "b", "c", "e"]);
    expect(foregroundPlanes(planes, 2, 8).map((item) => item.name)).toEqual(["b", "c"]);
  });

  it("lights the same windows for the same name", () => {
    expect(litWindows("alpha", 12, 0.5)).toEqual(litWindows("alpha", 12, 0.5));
    expect(litWindows("alpha", 12, 0).every((lit) => !lit)).toBe(true);
    expect(litWindows("alpha", 12, 1).every(Boolean)).toBe(true);
  });

  it("colors and orders the servers of a plant", () => {
    const node = (name, util, extra = {}) => ({ name, gpus: [{ utilization_pct: util }], ...extra });
    expect(nodeTone(node("n", 95))).toBe("is-full");
    expect(nodeTone(node("n", 60))).toBe("is-busy");
    expect(nodeTone(node("n", 20))).toBe("is-light");
    expect(nodeTone(node("n", 0))).toBe("is-idle");
    expect(nodeTone(node("n", 10, { hot: true }))).toBe("is-hot");
    const { cells, hidden } = plantCells({ nodes: [node("a", 10), node("b", 90), node("c", 5, { offline: true })] }, 2);
    expect(cells.map((item) => item.name)).toEqual(["c", "b"]);
    expect(hidden).toBe(1);
  });

  it("puts more people on the sidewalk when more agents work", () => {
    expect(walkerCount(0, 4)).toBe(1);
    expect(walkerCount(undefined, 4)).toBe(1);
    expect(walkerCount(0.5, 4)).toBe(3);
    expect(walkerCount(1, 4)).toBe(4);
    expect(walkerCount(2, 8)).toBe(8);
  });
});
