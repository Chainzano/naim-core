import { describe, expect, it } from "vitest";
import {
  annunciatorLamps,
  campusApiPath,
  emptyCampus,
  filterPlanes,
  inboxGroups,
  mergeCampus,
  parseFilter,
  parseSelection,
  sortPlanes,
  visibleWindow,
  worstStatus,
} from "./campus.js";

const plane = (name, status, extra = {}) => ({ name, status, district: "Research", plants: ["rack-a"], needs: 0, ...extra });

describe("campus data", () => {
  it("asks for a full answer first and for changes later", () => {
    expect(campusApiPath(emptyCampus())).toBe("/api/v1/campus");
    const campus = mergeCampus(emptyCampus(), { epoch: "e1", revision: 4, full: true, planes: [] });
    expect(campusApiPath(campus)).toBe("/api/v1/campus?epoch=e1&since=4");
  });

  it("applies full answers and deltas", () => {
    let campus = mergeCampus(emptyCampus(), {
      epoch: "e1", revision: 1, full: true, totals: { planes: 2 },
      districts: [{ name: "Research" }], plants: [{ name: "rack-a" }],
      planes: [plane("alpha", "ok"), plane("beta", "slow")],
    });
    expect(Object.keys(campus.planes)).toEqual(["alpha", "beta"]);
    campus = mergeCampus(campus, {
      epoch: "e1", revision: 2, full: false, totals: { planes: 1 },
      districts: [], plants: [], planes: [plane("alpha", "alarm")],
      removed: { districts: [], plants: [], planes: ["beta"] },
    });
    expect(campus.planes.alpha.status).toBe("alarm");
    expect(campus.planes.beta).toBeUndefined();
    expect(campus.districts.Research).toBeDefined();
    expect(campus.totals.planes).toBe(1);
    // A new epoch (controller restart) replaces the copy even without "full".
    campus = mergeCampus(campus, { epoch: "e2", revision: 1, full: false, planes: [plane("gamma", "ok")] });
    expect(Object.keys(campus.planes)).toEqual(["gamma"]);
  });

  it("sorts the worst first and keeps a stable order on request", () => {
    const planes = [plane("c", "ok"), plane("b", "alarm"), plane("a", "ok", { needs: 2 }), plane("d", "stopped")];
    expect(sortPlanes(planes).map((item) => item.name)).toEqual(["b", "a", "c", "d"]);
    expect(sortPlanes(planes, "name").map((item) => item.name)).toEqual(["a", "b", "c", "d"]);
    expect(worstStatus({ ok: 4, slow: 1 })).toBe("slow");
  });

  it("filters by district, plant, status, needs and words", () => {
    const planes = [
      plane("demoapp-chat", "slow", { district: "DemoApp AI", needs: 1 }),
      plane("demoapp-search", "ok", { district: "DemoApp AI", plants: ["rack-b"] }),
      plane("sampleapp-main", "slow"),
    ];
    const pick = (text) => filterPlanes(planes, parseFilter(text)).map((item) => item.name);
    expect(pick('district:"DemoApp AI"')).toEqual(["demoapp-chat", "demoapp-search"]);
    expect(pick("status:slow needs")).toEqual(["demoapp-chat"]);
    expect(pick("plant:rack-b")).toEqual(["demoapp-search"]);
    expect(pick("FABRI")).toEqual(["sampleapp-main"]);
  });

  it("lights the lamps of non-zero counts", () => {
    const lamps = annunciatorLamps({ statuses: { alarm: 2, ok: 5 }, needs: 3, hot_nodes: 0 });
    expect(lamps.find((lamp) => lamp.key === "alarm").count).toBe(2);
    expect(lamps.find((lamp) => lamp.key === "needs").filter).toBe("needs");
    expect(lamps.find((lamp) => lamp.key === "hot").count).toBe(0);
  });

  it("groups the planes that need the operator by district", () => {
    const groups = inboxGroups([
      plane("a", "ok", { district: "X", needs: 1, office: { pending_approvals: 1, open_questions: 0 } }),
      plane("b", "alarm", { district: "Y", needs: 3, office: { pending_approvals: 1, open_questions: 2 } }),
      plane("c", "ok", { district: "Y", needs: 1, office: { pending_approvals: 1, open_questions: 0 } }),
      plane("d", "ok", { district: "X" }),
    ]);
    expect(groups.map((group) => group.district)).toEqual(["Y", "X"]);
    expect(groups[0]).toMatchObject({ needs: 4, approvals: 2, questions: 2 });
    expect(groups[0].planes.map((item) => item.name)).toEqual(["b", "c"]);
  });

  it("draws only the visible window of a long list", () => {
    expect(visibleWindow(0, 400, 40, 2081)).toEqual({ first: 0, last: 18 });
    expect(visibleWindow(40000, 400, 40, 2081)).toEqual({ first: 992, last: 1018 });
    expect(visibleWindow(0, 400, 40, 3)).toEqual({ first: 0, last: 3 });
  });

  it("reads the selection", () => {
    expect(parseSelection("plane:alpha")).toEqual({ kind: "plane", name: "alpha" });
    expect(parseSelection("bad")).toBeNull();
  });
});
