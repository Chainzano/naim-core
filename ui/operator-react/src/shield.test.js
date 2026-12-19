import { describe, expect, it } from "vitest";
import {
  annunciatorWindows,
  buildMimic,
  feederState,
  needleAngle,
  nodeMemoryLevel,
  planesByNode,
  recorderPoints,
} from "./shield.js";

const hosts = [
  {
    node_name: "buildhost",
    plane_name: "lt-demoapp",
    observed_state: { instances: [{ plane_name: "sampleapp-train" }] },
    gpu_telemetry: { summary: { total_vram_mb: 1000, used_vram_mb: 950 } },
  },
  {
    node_name: "main",
    instance_runtimes: { items: [{ plane_name: "lt-demoapp" }] },
    cpu_telemetry: { summary: { total_memory_bytes: 200, used_memory_bytes: 50 } },
  },
];
const status = (host) => (host.node_name === "main" ? { indicatorClass: "is-critical", label: "stale" } : { indicatorClass: "is-healthy", label: "ready" });

describe("control board view model", () => {
  it("links planes to the nodes that run them", () => {
    const byNode = planesByNode(hosts);
    expect([...byNode.get("buildhost")].sort()).toEqual(["sampleapp-train", "lt-demoapp"]);
    expect([...byNode.get("main")]).toEqual(["lt-demoapp"]);
    expect(planesByNode([{ node_name: "" }]).size).toBe(0);
  });

  it("reads GPU memory first and host memory on CPU nodes", () => {
    expect(nodeMemoryLevel(hosts[0])).toEqual({ kind: "VRAM", level: 0.95, gpu: true });
    expect(nodeMemoryLevel(hosts[1])).toEqual({ kind: "RAM", level: 0.25, gpu: false });
    expect(nodeMemoryLevel({}).level).toBeNull();
  });

  it("gives each plane a breaker state", () => {
    expect(feederState({ state: "running" })).toBe("live");
    expect(feederState({ state: "running", staged_update: true })).toBe("update");
    expect(feederState({ state: "running", failed_assignments: 2 })).toBe("fault");
    expect(feederState({ state: "starting" })).toBe("switching");
    expect(feederState({ state: "stopped" })).toBe("off");
  });

  it("builds the mimic diagram", () => {
    const mimic = buildMimic(hosts, [{ name: "lt-demoapp", state: "running", plane_mode: "llm" }, { name: "lx", state: "stopped" }], status);
    expect(mimic.nodes.map((node) => [node.name, node.status, node.statusLabel])).toEqual([
      ["buildhost", "is-healthy", "ready"],
      ["main", "is-critical", "stale"],
    ]);
    expect(mimic.feeders[0]).toMatchObject({ name: "lt-demoapp", readout: "RUN", line: "llm", nodes: ["buildhost", "main"] });
    expect(mimic.feeders[1]).toMatchObject({ readout: "OFF", line: "off", nodes: [] });
    expect(mimic.busBottom).toBeGreaterThan(mimic.busTop);
    expect(mimic.height).toBeGreaterThan(mimic.feeders[1].y);
  });

  it("turns a level into a needle angle and history into recorder points", () => {
    expect(needleAngle(0)).toBe(-120);
    expect(needleAngle(1)).toBe(120);
    expect(needleAngle(2)).toBe(120);
    expect(needleAngle(null)).toBe(-120);
    expect(recorderPoints([{ value: 1 }])).toBe("");
    expect(recorderPoints([{ value: 0 }, { value: 4 }]).split(" ")).toEqual(["12.0,188.0", "408.0,12.0"]);
    // A flat line at a quarter of the total stays at a quarter of the paper.
    expect(recorderPoints([{ value: 1 }, { value: 1 }], 4).split(" ")).toEqual(["12.0,144.0", "408.0,144.0"]);
    expect(recorderPoints([{ value: 0 }, { value: 4 }], 0).split(" ")).toEqual(["12.0,188.0", "408.0,12.0"]);
    // A value above the total extends the scale.
    expect(recorderPoints([{ value: 0 }, { value: 8 }], 4).split(" ")).toEqual(["12.0,188.0", "408.0,12.0"]);
  });

  it("lights the annunciator windows", () => {
    const windows = annunciatorWindows({
      apiError: "",
      streamsHealthy: false,
      planes: [{ name: "a", state: "failed" }, { name: "b", state: "running", staged_update: true }],
      hosts,
      nodeStatus: status,
      maxGpuTemperatureC: 85,
      gpuTemperatureDeviceCount: 1,
      activeModelJobs: 0,
      activeTrainingJobs: 2,
      knowledgeClass: "is-critical",
      alarmLevels: { temperature_c: 85, memory_fraction: 0.9 },
    });
    expect(Object.fromEntries(windows.map((item) => [item.key, item.tone]))).toEqual({
      api: "off",
      streams: "amber",
      "plane-fault": "red",
      update: "amber",
      "node-down": "red",
      memory: "amber",
      "gpu-hot": "amber",
      models: "off",
      training: "amber",
      knowledge: "red",
    });
    expect(windows.find((item) => item.key === "memory").detail).toBe("buildhost 95%");
    expect(windows.find((item) => item.key === "node-down").detail).toBe("main");
    // The controller gives the levels.
    const alarm = (alarmLevels) =>
      annunciatorWindows({ hosts, maxGpuTemperatureC: 84, gpuTemperatureDeviceCount: 1, alarmLevels })
        .filter((item) => item.tone !== "off")
        .map((item) => item.key);
    expect(alarm({ temperature_c: 85, memory_fraction: 0.99 })).toEqual([]);
    expect(alarm({ temperature_c: 84, memory_fraction: 0.99 })).toEqual(["gpu-hot"]);
    expect(alarm(undefined)).toEqual([]);
  });
});
