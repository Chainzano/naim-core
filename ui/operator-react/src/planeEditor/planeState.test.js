import { describe, expect, it } from "vitest";
import { EMPTY_PLANE_DIALOG } from "../app/constants.js";
import { planes, planeSchema, planeTemplates } from "./planeContract.testdata.js";
import { changePlane } from "./planeDialog.js";
import { schemaErrors } from "./planeSchema.js";
import { buildMergePatch, toRequestJson } from "./formPatch.js";
import { addApplication, newPlaneState, withPlaneModel, withValue, withVoiceModel } from "./planeState.js";

function newDialog() {
  return {
    ...EMPTY_PLANE_DIALOG,
    mode: "new",
    schema: planeSchema,
    templates: planeTemplates,
    storedState: null,
    serverErrors: ["old message"],
    state: newPlaneState(planeTemplates.llm, "buildhost", "store01"),
  };
}

describe("plane state", () => {
  it("starts a new plane on the default nodes", () => {
    const { state } = newDialog();
    expect(state.placement.execution_node).toBe("buildhost");
    expect(state.model.materialization.source_node_name).toBe("store01");
  });

  it("derives names from the plane name until the operator writes another one", () => {
    let dialog = changePlane(newDialog(), (state) => ({ ...state, plane_name: "Demo One" }));
    expect(dialog.state.model.served_model_name).toBe("demo-one");
    expect(dialog.state.network.server_name).toBe("demo-one.local");
    expect(dialog.serverErrors).toEqual([]);
    dialog = changePlane(dialog, (state) => ({ ...state, network: { ...state.network, server_name: "own.example" } }));
    dialog = changePlane(dialog, (state) => ({ ...state, plane_name: "two" }));
    expect(dialog.state.network.server_name).toBe("own.example");
    expect(dialog.state.model.served_model_name).toBe("two");
  });

  it("changes the mode and back", () => {
    const compute = changePlane(newDialog(), (state) => ({ ...state, plane_name: "job", plane_mode: "compute" }));
    expect(compute.state).toMatchObject({ plane_name: "job", plane_mode: "compute", runtime: { engine: "custom" } });
    expect(Object.keys(compute.state)).not.toEqual(expect.arrayContaining(["model"]));
    expect(compute.state.interaction).toBeUndefined();
    const llm = changePlane(compute, (state) => ({ ...state, plane_mode: "llm" }));
    expect(llm.state.runtime.engine).toBe("llama.cpp");
    expect(llm.state.model.served_model_name).toBe("job");
  });

  it("drops the runtime fields that the new engine does not have", () => {
    let dialog = changePlane(newDialog(), (state) => ({
      ...state,
      runtime: { ...state.runtime, engine: "vllm", reasoning_parser: "qwen3", tensor_parallel_size: 1, distributed_backend: "mp" },
    }));
    dialog = changePlane(dialog, (state) => ({ ...state, runtime: { ...state.runtime, engine: "llama.cpp" } }));
    expect(dialog.state.runtime.reasoning_parser).toBeUndefined();
    expect(dialog.state.runtime.distributed_backend).toBeUndefined();
    expect(dialog.state.runtime).toMatchObject({ engine: "llama.cpp", workers: 1, max_model_len: 8192 });
  });

  const newPlane = planeTemplates.llm.desired_state_v2;

  it("takes the model from a template, and its engine only if the model needs another one", () => {
    const { state } = newDialog();
    const template = (engine, files) => ({
      ...newPlane,
      runtime: { ...newPlane.runtime, engine },
      model: { source: { type: "library", ref: "a", path: "/models/a" }, materialization: files, served_model_name: "other" },
    });
    const directory = withPlaneModel(state, template("vllm", { desired_output_format: "model-directory" }), newPlane);
    expect(directory.runtime).toEqual({ ...state.runtime, engine: "vllm" });
    expect(toRequestJson(directory.model.source)).toEqual({ type: "library", ref: "a", path: "/models/a" });
    expect(directory.model.served_model_name).toBe("new-plane");
    // The node of the model before does not stay.
    expect(directory.model.materialization.source_node_name).toBeUndefined();
    const file = withPlaneModel(directory, template("llama.cpp", { desired_output_format: "gguf" }), newPlane);
    expect(file.runtime.engine).toBe("vllm");
    expect(file.model.materialization.desired_output_format).toBe("gguf");
  });

  it("gives a voice service its model and a part of the GPU, and keeps own values", () => {
    const template = {
      features: { voice_maker: { enabled: true, model: { name: "ru", mount_path: "/models/qwen3-tts" } } },
      resources: { voice_maker: { gpu_enabled: true } },
    };
    const state = withVoiceModel({ features: { voice_maker: { prewarm: true, model: { env: "A" } } } }, "voice_maker", template);
    expect(state.features.voice_maker).toEqual({
      prewarm: true, model: { env: "A", name: "ru", mount_path: "/models/qwen3-tts" },
    });
    expect(state.resources.voice_maker.gpu_enabled).toBe(true);
    const own = { resources: { voice_maker: { gpu_enabled: false } } };
    expect(withVoiceModel(own, "voice_maker", template).resources).toEqual(own.resources);
  });

  it("moves one application into the list when another one comes", () => {
    const state = addApplication({ app: { enabled: true, image: "web:1" } });
    expect(state).toEqual({
      apps: [{ enabled: true, image: "web:1", primary: true }, { name: "app-2", enabled: true }],
    });
    expect(addApplication(state).apps[2].name).toBe("app-3");
  });

  function editDialog(plane) {
    return { ...newDialog(), mode: "edit", planeName: plane.plane_name, state: plane, storedState: plane };
  }
  const set = (path, value) => (state) => withValue(state, path, value);
  const patchOf = ({ state, storedState }) => buildMergePatch(storedState, toRequestJson(state));

  it("gives a correct plane after a change of the engine, and comes back without a change", () => {
    for (const plane of [planes[0], planes[4], planes[6]]) {
      const { engine } = plane.runtime;
      const other = engine === "vllm" ? "llama.cpp" : "vllm";
      const changed = changePlane(editDialog(plane), set(["runtime", "engine"], other));
      expect(schemaErrors(toRequestJson(changed.state), planeSchema)).toEqual([]);
      expect(changed.state.infer?.replicas === undefined).toBe(other === "vllm");
      expect(patchOf(changePlane(changed, set(["runtime", "engine"], engine))).runtime).toBeUndefined();
    }
  });

  it("comes back from another mode without a change", () => {
    for (const plane of [planes[0], planes[6]]) {
      const same = changePlane(editDialog(plane), set(["plane_mode"], "llm"));
      expect(patchOf(same)).toEqual(plane.plane_mode ? {} : { plane_mode: "llm" });
      const compute = changePlane(editDialog(plane), set(["plane_mode"], "compute"));
      expect(schemaErrors(toRequestJson(compute.state), planeSchema)).toEqual([]);
      expect(patchOf(changePlane(compute, set(["plane_mode"], plane.plane_mode)))).toEqual({});
    }
  });

  it("turns Skills off and on with their selection", () => {
    const plane = planes.find(({ skills }) => skills?.enabled && skills.programs?.enabled);
    const { interaction: _interaction, office: _office, ...stored } = plane;
    const off = changePlane(editDialog(stored), set(["skills", "enabled"], false));
    expect(off.state.skills.factory_skill_ids).toBeUndefined();
    expect(schemaErrors(toRequestJson(off.state), planeSchema)).toEqual([]);
    expect(patchOf(changePlane(off, set(["skills", "enabled"], true)))).toEqual({});
  });

  it("removes an object or a list when the operator clears it", () => {
    const plane = {
      ...planes[0],
      placement: { execution_node: "a", app_host: { address: "b", ssh_key_path: "/k" } },
      worker: { gpu_devices: ["0", "1"], storage: { size_gb: 4 } },
      hooks: {},
    };
    let dialog = editDialog(plane);
    dialog = changePlane(dialog, set(["placement", "app_host"], { address: undefined, ssh_key_path: undefined }));
    dialog = changePlane(dialog, set(["worker"], { gpu_devices: [], gpu_device: "0", storage: {} }));
    expect(patchOf(dialog)).toEqual({
      placement: { app_host: null },
      worker: { gpu_devices: null, gpu_device: "0", storage: null },
    });
  });

  it("keeps a new empty entry of a map", () => {
    const dialog = changePlane(newDialog(), set(["interaction", "profiles"], { newKey: {} }));
    expect(dialog.state.interaction.profiles).toEqual({ newKey: {} });
  });

  it("drops the GPU part of a worker that uses the GPU alone", () => {
    const dialog = editDialog({ ...planes[0], resources: { worker: { share_mode: "shared", gpu_fraction: 0.45 } } });
    const alone = changePlane(dialog, set(["resources", "worker", "share_mode"], "exclusive"));
    expect(alone.state.resources.worker).toEqual({ share_mode: "exclusive" });
    expect(patchOf(changePlane(alone, set(["resources", "worker", "share_mode"], "shared")))).toEqual({});
  });

  it("keeps unknown fields of the model when another model is selected", () => {
    const { model } = withPlaneModel(
      { model: { source: { type: "url", url: "http://a", later: 1 }, materialization: { later: 2 } } },
      { ...newPlane, model: { source: { type: "library" }, materialization: {} } },
      newPlane,
    );
    expect(model.source).toMatchObject({ type: "library", later: 1, url: undefined });
    expect(model.materialization.later).toBe(2);
  });

  it("keeps the dropped values through a second change", () => {
    const stored = { ...planes[0], skills: { enabled: true, factory_skill_ids: ["a"] } };
    const skills = (on) => set(["skills", "enabled"], on);
    const engine = (name) => set(["runtime", "engine"], name);
    const mode = (name) => set(["plane_mode"], name);
    const first = stored.runtime.engine;
    const second = first === "vllm" ? "llama.cpp" : "vllm";
    for (const changes of [
      [skills(false), engine(second), skills(true), engine(first)],
      [skills(false), mode("compute"), mode(stored.plane_mode), skills(true)],
      [engine(second), mode("compute"), mode(stored.plane_mode), engine(first)],
    ]) {
      expect(patchOf(changes.reduce(changePlane, editDialog(stored)))).toEqual({});
    }
  });

  it("does not write a node for a plane that has none", () => {
    const { placement: _placement, ...plane } = planes[0];
    expect(patchOf(changePlane(editDialog(plane), set(["plane_mode"], "compute"))).placement).toBeUndefined();
  });

  it("keeps a stored section when its last field is cleared", () => {
    const dialog = changePlane(editDialog({ ...planes[0], app: { image: "a" } }), set(["app"], { image: undefined }));
    expect(dialog.state.app).toEqual({});
  });
});
