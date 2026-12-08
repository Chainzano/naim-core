import React, { useEffect, useId, useMemo, useRef, useState } from "react";
import * as THREE from "three";
import { OrbitControls } from "three/addons/controls/OrbitControls.js";
import { reportUnauthorized } from "./app/api.js";
import { publicPath } from "./publicPath.js";
import { uiZoom } from "./uiScale.js";
import {
  categoryKey,
  categoryIndex,
  GRAPH_PALETTE,
  nodeRadius,
  normalizeGraph,
  mergeGraph,
  seedPosition,
} from "./knowledgeGraphModel.js";
import { KnowledgeGraphActivity } from "./KnowledgeGraphActivity.jsx";
import { activityEffects } from "./knowledgeGraphActivity.js";
import {
  graphEdgePaths,
  edgePoint,
  EDGE_STEPS,
} from "./knowledgeGraphEdges.js";
import "./knowledgeGraph.css";

const EMPTY_SELECTION = [];
export function KnowledgeGraph({
  graph,
  selectedKnowledgeIds = EMPTY_SELECTION,
  onSelect,
  apiBase = "/api/v1/knowledge-vault",
  variant = "overview",
  loading = false,
}) {
  const uid = useId();
  const [data, setData] = useState(() => normalizeGraph(graph));
  const [query, setQuery] = useState("");
  const [mode, setMode] = useState("type");
  const [direction, setDirection] = useState("both");
  const [relationType, setRelationType] = useState("");
  const [selectedId, setSelectedId] = useState("");
  const [error, setError] = useState("");
  const [gpuError, setGpuError] = useState("");
  const [busy, setBusy] = useState(false);
  const [record, setRecord] = useState(null);
  const [hovered, setHovered] = useState("");
  const [pins, setPins] = useState([]);
  const [activityNotice, setActivityNotice] = useState("");
  const [motion, setMotion] = useState(
    () => !window.matchMedia?.("(prefers-reduced-motion: reduce)").matches,
  );
  const mount = useRef(null),
    scene = useRef(null),
    positions = useRef({}),
    current = useRef({});
  const requests = useRef(new Set());
  const api = publicPath(apiBase);
  current.current = {
    data,
    selectedId,
    selectedKnowledgeIds,
    onSelect,
    mode,
    motion,
  };
  useEffect(() => {
    setData(normalizeGraph(graph));
  }, [graph]);
  useEffect(() => {
    positions.current = {};
    setSelectedId("");
    setRecord(null);
    setError("");
    return () => {
      for (const controller of requests.current) controller.abort();
      requests.current.clear();
    };
  }, [api]);
  useEffect(() => {
    const preference = window.matchMedia?.("(prefers-reduced-motion: reduce)");
    const change = () => {
      if (preference.matches) setMotion(false);
    };
    preference?.addEventListener("change", change);
    return () => preference?.removeEventListener("change", change);
  }, []);
  const shown = useMemo(() => {
    const search = query.trim().toLocaleLowerCase();
    const nodes = data.nodes.filter(
      (node) =>
        !search ||
        `${node.title} ${node.type} ${(node.tags || []).join(" ")}`
          .toLocaleLowerCase()
          .includes(search),
    );
    const ids = new Set(nodes.map((node) => node.id));
    return {
      ...data,
      nodes,
      edges: data.edges.filter(
        (edge) =>
          ids.has(edge.source) &&
          ids.has(edge.target) &&
          (!relationType || edge.type === relationType) &&
          (!selectedId ||
            direction === "both" ||
            (direction === "incoming"
              ? edge.target === selectedId
              : edge.source === selectedId)),
      ),
    };
  }, [data, query, direction, selectedId, relationType]);
  const selected = data.nodes.find((node) => node.id === selectedId);
  const categories = useMemo(
    () =>
      [...new Set(shown.nodes.map((node) => categoryKey(node, mode)))].sort(),
    [shown.nodes, mode],
  );
  async function request(path, body, method = "POST") {
    const controller = new AbortController();
    requests.current.add(controller);
    try {
      const response = await fetch(`${api}/${path}`, {
        method,
        signal: controller.signal,
        headers: { "Content-Type": "application/json" },
        ...(method === "GET" ? {} : { body: JSON.stringify(body) }),
      });
      const result = await response.json();
      reportUnauthorized(response.status, result);
      if (!response.ok)
        throw new Error(
          response.status === 409
            ? "Knowledge changed. Refresh the graph before expanding."
            : result.message || "Unable to load knowledge. Try again.",
        );
      return result;
    } finally {
      requests.current.delete(controller);
    }
  }
  async function expand() {
    if (!selected || busy) return;
    setBusy(true);
    setError("");
    try {
      const result = await request("graph-neighborhood", {
        center_id: selected.block_id,
        depth: 1,
        direction,
        ...(relationType ? { relation_types: [relationType] } : {}),
        snapshot_id: data.snapshot_id,
      });
      setData((previous) => mergeGraph(previous, result));
    } catch (failure) {
      if (failure.name !== "AbortError") setError(failure.message);
    } finally {
      setBusy(false);
    }
  }
  async function loadMore() {
    if (!data.next_cursor || busy) return;
    setBusy(true);
    setError("");
    try {
      const result = await request("graph-overview", {
        cursor: data.next_cursor,
      });
      setData((previous) => ({
        ...mergeGraph(previous, result),
        partial: result.partial,
        next_cursor: result.next_cursor,
      }));
    } catch (failure) {
      if (failure.name !== "AbortError") setError(failure.message);
    } finally {
      setBusy(false);
    }
  }
  useEffect(() => {
    if (query.trim().length < 2) return undefined;
    let active = true;
    const timer = setTimeout(async () => {
      try {
        const matches = await request("search", {
          query: query.trim(),
          limit: 50,
        });
        const ids = (matches.results || [])
          .filter((item) => !item.mode || item.mode === "full")
          .map((item) => item.block_id)
          .filter(Boolean);
        if (!active || !ids.length) return;
        const result = await request("graph-neighborhood", {
          center_ids: ids,
          depth: 0,
          snapshot_id: data.snapshot_id,
        });
        if (active) setData((previous) => mergeGraph(previous, result));
      } catch (failure) {
        if (active && failure.name !== "AbortError") setError(failure.message);
      }
    }, 300);
    return () => {
      active = false;
      clearTimeout(timer);
    };
  }, [query, api]);
  useEffect(() => {
    setRecord(null);
    if (!selected) return;
    const controller = new AbortController();
    requests.current.add(controller);
    fetch(`${api}/blocks/${encodeURIComponent(selected.block_id)}`, {
      signal: controller.signal,
    })
      .then(async (response) => {
        reportUnauthorized(response.status);
        if (!response.ok)
          throw new Error(
            "Unable to open this record. Try selecting it again.",
          );
        return response.json();
      })
      .then((value) => setRecord(value.block || value))
      .catch((failure) => {
        if (failure.name !== "AbortError") setError(failure.message);
      })
      .finally(() => requests.current.delete(controller));
    return () => controller.abort();
  }, [selectedId, api]);
  useEffect(() => {
    const host = mount.current;
    let renderer;
    try {
      const canvas = document.createElement("canvas");
      const context = canvas.getContext("webgl2", {
        antialias: true,
        alpha: true,
      });
      if (!context) {
        setGpuError("3D rendering is unavailable. Use the record list below.");
        return undefined;
      }
      renderer = new THREE.WebGLRenderer({
        canvas,
        context,
        antialias: true,
        alpha: true,
      });
    } catch {
      setGpuError("3D rendering is unavailable. Use the record list below.");
      return undefined;
    }
    // Under the UI zoom the canvas is magnified on the screen: draw it with the zoom.
    renderer.setPixelRatio(Math.min((window.devicePixelRatio || 1) * uiZoom(), 2));
    renderer.domElement.setAttribute(
      "aria-label",
      "Knowledge graph. Use the controls and record list to select and explore nodes.",
    );
    renderer.domElement.setAttribute("role", "img");
    host.appendChild(renderer.domElement);
    const world = new THREE.Scene();
    const camera = new THREE.PerspectiveCamera(45, 1, 0.1, 100000);
    camera.position.set(0, 100, 800);
    const controls = new OrbitControls(camera, renderer.domElement);
    controls.enableDamping = false;
    controls.minDistance = 20;
    controls.maxDistance = 20000;
    let frame = 0,
      disposed = false;
    const state = {
      effects: [],
      included: new Set(),
      renderer,
      world,
      camera,
      controls,
      meshes: null,
      links: null,
      nodes: [],
      targets: {},
      pins: new Set(),
      rings: [],
      first: true,
    };
    const halo = new THREE.InstancedMesh(
      new THREE.RingGeometry(1, 1.13, 24),
      new THREE.MeshBasicMaterial({
        transparent: true,
        opacity: 0.65,
        side: THREE.DoubleSide,
        depthWrite: false,
      }),
      256,
    );
    const sparks = new THREE.InstancedMesh(
      new THREE.SphereGeometry(1, 8, 6),
      new THREE.MeshBasicMaterial({ color: 0xe4f5ff }),
      256,
    );
    halo.count = 0;
    sparks.count = 0;
    halo.frustumCulled = false;
    sparks.frustumCulled = false;
    world.add(halo, sparks);
    const matrix = new THREE.Object3D(),
      color = new THREE.Color();
    function render() {
      frame = 0;
      if (
        disposed ||
        document.hidden ||
        (!host.checkVisibility?.() && host.getClientRects().length === 0)
      )
        return;
      let settling = false;
      let geometryMoved = Boolean(state.dirty);
      if (state.meshes) {
        matrix.quaternion.identity();
        state.nodes.forEach((node, index) => {
          const point = (positions.current[node.id] ||= seedPosition(node.id));
          const target = state.targets[node.id];
          if (target && !state.pins.has(node.id)) {
            const distance = Math.hypot(
              target.x - point.x,
              target.y - point.y,
              target.z - point.z,
            );
            geometryMoved ||= distance > 0.001;
            const t = current.current.motion && distance > 0.2 ? 0.18 : 1;
            point.x += (target.x - point.x) * t;
            point.y += (target.y - point.y) * t;
            point.z += (target.z - point.z) * t;
            settling ||= t < 1;
          }
          matrix.position.set(point.x, point.y, point.z);
          matrix.scale.setScalar(nodeRadius(node.degree));
          matrix.updateMatrix();
          state.meshes.setMatrixAt(index, matrix.matrix);
        });
        state.meshes.instanceMatrix.needsUpdate = true;
        state.meshes.computeBoundingSphere();
        if (geometryMoved) {
          const points = state.links.geometry.attributes.position.array;
          let offset = 0;
          for (const edge of state.edgePaths) {
            for (let step = 0; step < EDGE_STEPS; step++) {
              const from = edgePoint(
                edge,
                positions.current,
                step / EDGE_STEPS,
              );
              const to = edgePoint(
                edge,
                positions.current,
                (step + 1) / EDGE_STEPS,
              );
              points.set([from.x, from.y, from.z, to.x, to.y, to.z], offset);
              offset += 6;
            }
          }
          state.links.geometry.attributes.position.needsUpdate = true;
          state.links.geometry.computeBoundingSphere();
          let arrow = 0;
          const up = new THREE.Vector3(0, 1, 0);
          for (const edge of state.edgePaths) {
            if (!edge.directed && edge.type === "related") continue;
            const point = edgePoint(edge, positions.current, 0.68),
              next = edgePoint(edge, positions.current, 0.7);
            const tangent = new THREE.Vector3(
              next.x - point.x,
              next.y - point.y,
              next.z - point.z,
            ).normalize();
            matrix.position.set(point.x, point.y, point.z);
            matrix.scale.setScalar(1);
            matrix.quaternion.setFromUnitVectors(up, tangent);
            matrix.updateMatrix();
            state.arrows.setMatrixAt(arrow++, matrix.matrix);
          }
          state.arrows.count = arrow;
          state.arrows.instanceMatrix.needsUpdate = true;
          state.dirty = false;
        }
        for (const ring of state.rings) {
          const point = positions.current[ring.userData.id];
          if (point) ring.position.set(point.x, point.y, point.z);
          ring.quaternion.copy(camera.quaternion);
        }
      }
      const now = performance.now();
      state.effects = state.effects.filter(
        (effect) => now - effect.start < (effect.kind === "edge" ? 700 : 600),
      );
      let halos = 0,
        particles = 0;
      for (const id of state.included) {
        if (halos >= 256) break;
        const point = positions.current[id],
          node = state.nodeMap?.get(id);
        if (!point || !node) continue;
        matrix.position.set(point.x, point.y, point.z);
        matrix.quaternion.copy(camera.quaternion);
        matrix.scale.setScalar(nodeRadius(node.degree) + 4);
        matrix.updateMatrix();
        halo.setMatrixAt(halos, matrix.matrix);
        halo.setColorAt(halos++, color.set(0x9fe4ff).multiplyScalar(0.65));
      }
      for (const effect of state.effects) {
        const elapsed =
          (now - effect.start) / (effect.kind === "edge" ? 700 : 600);
        if (effect.kind === "edge" && particles < 256) {
          const from = positions.current[effect.source],
            to = positions.current[effect.target];
          if (!from || !to) continue;
          const path = state.edgePathById?.get(effect.event.relation_id);
          if (!path) continue;
          const progress =
            path.source === effect.source ? elapsed : 1 - elapsed;
          const point = edgePoint(path, positions.current, progress);
          matrix.position.set(point.x, point.y, point.z);
          matrix.scale.setScalar(2.4);
          matrix.quaternion.identity();
          matrix.updateMatrix();
          sparks.setMatrixAt(particles++, matrix.matrix);
        } else if (effect.kind === "node" && halos < 256) {
          const point = positions.current[effect.id],
            node = state.nodeMap?.get(effect.id);
          if (!point || !node) continue;
          matrix.position.set(point.x, point.y, point.z);
          matrix.quaternion.copy(camera.quaternion);
          matrix.scale.setScalar(nodeRadius(node.degree) + 3 + elapsed * 12);
          matrix.updateMatrix();
          halo.setMatrixAt(halos, matrix.matrix);
          halo.setColorAt(
            halos++,
            color.set(0xe6f4ff).multiplyScalar(1 - elapsed),
          );
        }
      }
      halo.count = halos;
      sparks.count = particles;
      if (halos) {
        halo.instanceMatrix.needsUpdate = true;
        if (halo.instanceColor) halo.instanceColor.needsUpdate = true;
      }
      if (particles) sparks.instanceMatrix.needsUpdate = true;
      const pulseCount = String(state.effects.length);
      if (renderer.domElement.dataset.activePulses !== pulseCount)
        renderer.domElement.dataset.activePulses = pulseCount;
      renderer.render(world, camera);
      if (settling || state.effects.length) invalidate();
    }
    function invalidate() {
      if (!frame && !disposed) frame = requestAnimationFrame(render);
    }
    state.invalidate = invalidate;
    state.fit = () => {
      const box = new THREE.Box3();
      state.nodes.forEach((node) => {
        const p = positions.current[node.id];
        if (p) box.expandByPoint(new THREE.Vector3(p.x, p.y, p.z));
      });
      if (box.isEmpty()) return;
      const center = box.getCenter(new THREE.Vector3());
      const size = box.getSize(new THREE.Vector3());
      const distance = Math.max(
        180,
        Math.max(size.y, size.x / camera.aspect, size.z) /
          (2 * Math.tan(THREE.MathUtils.degToRad(camera.fov / 2))) +
          90,
      );
      controls.target.copy(center);
      camera.position
        .copy(center)
        .add(
          new THREE.Vector3(0.15, 0.12, 1).normalize().multiplyScalar(distance),
        );
      controls.update();
      invalidate();
    };
    state.focus = (id) => {
      const point = positions.current[id];
      if (!point) return;
      const target = new THREE.Vector3(point.x, point.y, point.z);
      camera.position.sub(controls.target).setLength(170).add(target);
      controls.target.copy(target);
      controls.update();
      invalidate();
    };
    const resize = () => {
      const width = host.clientWidth,
        height = host.clientHeight;
      if (!width || !height) return;
      camera.aspect = width / height;
      camera.updateProjectionMatrix();
      renderer.setSize(width, height);
      invalidate();
    };
    const observer = new ResizeObserver(resize);
    observer.observe(host);
    resize();
    controls.addEventListener("change", invalidate);
    const ray = new THREE.Raycaster(),
      pointer = new THREE.Vector2(),
      plane = new THREE.Plane();
    let dragged = null,
      start = null,
      moved = false;
    function pointRay(event) {
      const box = renderer.domElement.getBoundingClientRect();
      pointer.set(
        ((event.clientX - box.left) / box.width) * 2 - 1,
        (-(event.clientY - box.top) / box.height) * 2 + 1,
      );
      ray.setFromCamera(pointer, camera);
    }
    const down = (event) => {
      if (event.button !== 0 || !state.meshes) return;
      pointRay(event);
      const hit = ray.intersectObject(state.meshes)[0];
      if (!hit) return;
      dragged = state.nodes[hit.instanceId];
      start = { x: event.clientX, y: event.clientY };
      moved = false;
      controls.enabled = false;
      const p = positions.current[dragged.id];
      plane.setFromNormalAndCoplanarPoint(
        camera.getWorldDirection(new THREE.Vector3()),
        new THREE.Vector3(p.x, p.y, p.z),
      );
      renderer.domElement.setPointerCapture(event.pointerId);
      event.stopImmediatePropagation();
      setSelectedId(dragged.id);
    };
    const move = (event) => {
      if (!dragged) {
        if (event.pointerType !== "touch" && state.meshes) {
          pointRay(event);
          const hit = ray.intersectObject(state.meshes)[0];
          setHovered(hit ? state.nodes[hit.instanceId]?.title || "" : "");
        }
        return;
      }
      moved ||=
        Math.hypot(event.clientX - start.x, event.clientY - start.y) > 4;
      if (!moved) return;
      pointRay(event);
      const p = ray.ray.intersectPlane(plane, new THREE.Vector3());
      if (p) {
        positions.current[dragged.id] = {
          x: p.x,
          y: p.y,
          z: p.z,
          fx: p.x,
          fy: p.y,
          fz: p.z,
        };
        state.pins.add(dragged.id);
        state.dirty = true;
        invalidate();
      }
    };
    const up = (event) => {
      if (!dragged) return;
      if (!moved) current.current.onSelect?.(dragged);
      setPins([...state.pins]);
      dragged = null;
      controls.enabled = true;
      renderer.domElement.releasePointerCapture?.(event.pointerId);
      invalidate();
    };
    renderer.domElement.addEventListener("pointerdown", down, true);
    renderer.domElement.addEventListener("pointermove", move);
    renderer.domElement.addEventListener("pointerup", up);
    renderer.domElement.addEventListener("pointercancel", up);
    const contextLost = (event) => {
      event.preventDefault();
      setGpuError(
        "3D rendering stopped. Use the record list or reload the page.",
      );
    };
    renderer.domElement.addEventListener("webglcontextlost", contextLost);
    const visibility = () => {
      if (!document.hidden) invalidate();
    };
    document.addEventListener("visibilitychange", visibility);
    scene.current = state;
    invalidate();
    return () => {
      disposed = true;
      cancelAnimationFrame(frame);
      observer.disconnect();
      controls.dispose();
      document.removeEventListener("visibilitychange", visibility);
      renderer.domElement.removeEventListener("pointerdown", down, true);
      renderer.domElement.removeEventListener("pointermove", move);
      renderer.domElement.removeEventListener("pointerup", up);
      renderer.domElement.removeEventListener("pointercancel", up);
      renderer.domElement.removeEventListener("webglcontextlost", contextLost);
      world.traverse((object) => {
        object.geometry?.dispose();
        if (object.material) object.material.dispose();
      });
      renderer.dispose();
      renderer.domElement.remove();
      scene.current = null;
    };
  }, []);
  useEffect(() => {
    const state = scene.current;
    if (!state) return;
    for (const object of [
      state.meshes,
      state.links,
      state.arrows,
      ...state.rings,
    ]) {
      if (object) {
        state.world.remove(object);
        object.geometry.dispose();
        object.material.dispose();
      }
    }
    state.rings = [];
    state.nodes = shown.nodes;
    state.edges = shown.edges;
    state.edgePaths = graphEdgePaths(shown.edges);
    state.edgePathById = new Map(
      state.edgePaths.map((edge) => [edge.id, edge]),
    );
    state.dirty = true;
    state.meshes = new THREE.InstancedMesh(
      new THREE.SphereGeometry(1, 12, 8),
      new THREE.MeshBasicMaterial(),
      shown.nodes.length,
    );
    state.meshes.frustumCulled = false;
    state.links = new THREE.LineSegments(
      new THREE.BufferGeometry(),
      new THREE.LineBasicMaterial({
        color: 0x7892a5,
        transparent: true,
        opacity: 0.28,
        depthWrite: false,
      }),
    );
    state.links.geometry.setAttribute(
      "position",
      new THREE.BufferAttribute(
        new Float32Array(shown.edges.length * EDGE_STEPS * 6),
        3,
      ),
    );
    state.arrows = new THREE.InstancedMesh(
      new THREE.ConeGeometry(1.3, 4, 3),
      new THREE.MeshBasicMaterial({
        color: 0x9aafbf,
        transparent: true,
        opacity: 0.6,
      }),
      shown.edges.length,
    );
    state.arrows.frustumCulled = false;
    state.world.add(state.links, state.meshes, state.arrows);
    state.adjacent = new Set(
      shown.edges
        .filter(
          (edge) => edge.source === selectedId || edge.target === selectedId,
        )
        .flatMap((edge) => [edge.source, edge.target]),
    );
    state.nodeMap = new Map(shown.nodes.map((node) => [node.id, node]));
    shown.nodes.forEach((node, index) => {
      const color = new THREE.Color(
        GRAPH_PALETTE[categoryIndex(categoryKey(node, mode))],
      );
      if (selectedId && selectedId !== node.id && !state.adjacent.has(node.id))
        color.multiplyScalar(0.45);
      state.meshes.setColorAt(index, color);
    });
    if (state.meshes.instanceColor)
      state.meshes.instanceColor.needsUpdate = true;
    for (const node of shown.nodes.filter(
      (node) =>
        node.id === selectedId ||
        selectedKnowledgeIds.includes(node.knowledge_id),
    )) {
      const radius = nodeRadius(node.degree) + 3;
      const ring = new THREE.Mesh(
        new THREE.RingGeometry(radius, radius + 1, 36),
        new THREE.MeshBasicMaterial({
          color: node.id === selectedId ? 0xffffff : 0x62dba1,
          side: THREE.DoubleSide,
        }),
      );
      ring.userData.id = node.id;
      state.rings.push(ring);
      state.world.add(ring);
    }
    state.invalidate();
  }, [shown, selectedId, selectedKnowledgeIds, mode]);
  useEffect(() => {
    const state = scene.current;
    if (!state || !data.nodes.length) return;
    const worker = new Worker(
      new URL("./knowledgeGraphLayout.worker.js", import.meta.url),
      { type: "module" },
    );
    worker.onmessage = ({ data: result }) => {
      if (result.error) {
        setError(
          "Unable to arrange this graph. You can still explore the records.",
        );
        return;
      }
      state.dirty = true;
      state.targets = Object.fromEntries(
        result.positions.map((point) => [point.id, point]),
      );
      if (state.first || !current.current.motion) {
        for (const point of result.positions)
          if (!state.pins.has(point.id)) positions.current[point.id] = point;
        if (state.first) {
          state.fit();
          state.first = false;
        }
      }
      state.invalidate();
    };
    worker.onerror = () =>
      setError("Unable to arrange this graph. Refresh to try again.");
    worker.postMessage({
      sequence: 1,
      nodes: data.nodes,
      edges: data.edges,
      previous: positions.current,
    });
    return () => worker.terminate();
  }, [data.nodes, data.edges]);
  useEffect(() => {
    scene.current?.invalidate();
  }, [motion]);
  function receiveActivity(events) {
    const state = scene.current;
    if (!state) return;
    const result = activityEffects(
      events,
      new Set(state.nodes.map((node) => node.id)),
      new Set(state.edges.map((edge) => edge.id)),
    );
    for (const effect of result.effects) {
      if (effect.kind === "included" || !current.current.motion)
        state.included.add(effect.id || effect.target);
      else state.effects.push({ ...effect, start: performance.now() });
    }
    state.effects = state.effects.slice(-256);
    if (state.included.size > 256)
      state.included = new Set([...state.included].slice(-256));
    if (result.unloaded || result.aggregated)
      setActivityNotice(
        `${result.unloaded} events refer to unloaded records; ${result.aggregated} effects were grouped.`,
      );
    state.invalidate();
  }
  function clearActivity() {
    const state = scene.current;
    if (state) {
      state.effects = [];
      state.included.clear();
      state.invalidate();
    }
    setActivityNotice("");
  }
  return (
    <div className={`knowledge-graph knowledge-graph-${variant}`}>
      <div className="knowledge-graph-toolbar">
        <label htmlFor={`${uid}-search`}>
          Find records
          <input
            id={`${uid}-search`}
            type="search"
            value={query}
            onChange={(event) => setQuery(event.target.value)}
          />
        </label>
        <label htmlFor={`${uid}-color`}>
          Color by
          <select
            id={`${uid}-color`}
            value={mode}
            onChange={(event) => setMode(event.target.value)}
          >
            <option value="type">Type</option>
            <option value="tag">Tag</option>
          </select>
        </label>
        <button
          className="ghost-button"
          type="button"
          disabled={Boolean(gpuError)}
          onClick={() => scene.current?.fit()}
        >
          Fit graph
        </button>
        <button
          className="ghost-button"
          type="button"
          disabled={Boolean(gpuError)}
          onClick={() => {
            const state = scene.current;
            if (state) {
              state.camera.position
                .sub(state.controls.target)
                .multiplyScalar(0.8)
                .add(state.controls.target);
              state.controls.update();
              state.invalidate();
            }
          }}
        >
          Zoom in
        </button>
        <button
          className="ghost-button"
          type="button"
          disabled={Boolean(gpuError)}
          onClick={() => {
            const state = scene.current;
            if (state) {
              state.camera.position
                .sub(state.controls.target)
                .multiplyScalar(1.25)
                .add(state.controls.target);
              state.controls.update();
              state.invalidate();
            }
          }}
        >
          Zoom out
        </button>
        <label className="knowledge-graph-check">
          <input
            type="checkbox"
            checked={motion}
            onChange={(event) => setMotion(event.target.checked)}
          />
          Animate layout
        </label>
      </div>
      <div className="knowledge-graph-status" role="status">
        {loading ? "Loading knowledge · " : ""}
        {shown.nodes.length} records · {shown.edges.length} relations
        {` · ${shown.edges.filter((edge) => edge.origin === "index_payload").length} index links`}
        {data.index_links?.state && ` · Link index: ${data.index_links.state}`}
        {data.partial ? " · Partial graph" : ""}
      </div>
      {error && (
        <p className="error-banner" role="alert">
          {error}
        </p>
      )}
      <div className="knowledge-graph-workspace">
        <div className="knowledge-graph-canvas" ref={mount}>
          {hovered && <div className="knowledge-graph-tooltip">{hovered}</div>}
          {!shown.nodes.length && (
            <p className="knowledge-graph-empty">
              {loading
                ? "Loading knowledge records…"
                : query
                  ? "No matching records. Clear the search to show the graph."
                  : "No knowledge records in this view."}
            </p>
          )}
          {gpuError && (
            <p
              className="knowledge-graph-fallback"
              data-testid="knowledge-graph-fallback"
            >
              {gpuError}
            </p>
          )}
        </div>
        {selected && (
          <aside
            className="knowledge-graph-details"
            aria-label="Selected record"
          >
            <h3>{selected.title || selected.id}</h3>
            <p>{categoryKey(selected, mode)}</p>
            <p>
              {selected.degree_complete
                ? selected.degree
                : `At least ${selected.degree}`}{" "}
              relations · {selected.version_state || "record"}
            </p>
            <div className="knowledge-graph-detail-actions">
              <button
                type="button"
                className="ghost-button"
                disabled={Boolean(gpuError)}
                onClick={() => scene.current?.focus(selectedId)}
              >
                Focus record
              </button>
              <button
                type="button"
                className="ghost-button"
                onClick={() => {
                  const state = scene.current;
                  const point = positions.current[selectedId];
                  if (state && point) {
                    if (state.pins.has(selectedId)) {
                      state.pins.delete(selectedId);
                      delete point.fx;
                      delete point.fy;
                      delete point.fz;
                    } else {
                      state.pins.add(selectedId);
                      Object.assign(point, {
                        fx: point.x,
                        fy: point.y,
                        fz: point.z,
                      });
                    }
                    setPins([...state.pins]);
                    state.invalidate();
                  }
                }}
                disabled={Boolean(gpuError)}
                aria-pressed={pins.includes(selectedId)}
              >
                {pins.includes(selectedId) ? "Unpin record" : "Pin record"}
              </button>
              <button
                type="button"
                className="ghost-button"
                onClick={expand}
                disabled={busy}
              >
                Expand neighbors
              </button>
            </div>
            <label htmlFor={`${uid}-direction`}>
              Direction
              <select
                id={`${uid}-direction`}
                value={direction}
                onChange={(event) => setDirection(event.target.value)}
              >
                <option value="both">Both directions</option>
                <option value="incoming">Incoming</option>
                <option value="outgoing">Outgoing</option>
              </select>
            </label>
            <label htmlFor={`${uid}-relation`}>
              Relation type
              <select
                id={`${uid}-relation`}
                value={relationType}
                onChange={(event) => setRelationType(event.target.value)}
              >
                <option value="">All types</option>
                {[...new Set(data.edges.map((edge) => edge.type))]
                  .sort()
                  .map((type) => (
                    <option key={type}>{type}</option>
                  ))}
              </select>
            </label>
            <p className="knowledge-graph-id">
              {selected.knowledge_id || selected.id}
            </p>
            {record && (
              <div className="knowledge-graph-body">
                {record.body ||
                  record.summary ||
                  "This record has no text body."}
              </div>
            )}
            <button
              type="button"
              className="ghost-button"
              onClick={() => setSelectedId("")}
            >
              Close details
            </button>
          </aside>
        )}
      </div>
      <div
        className="knowledge-graph-legend"
        role="group"
        aria-label="Category legend"
      >
        {categories.map((key) => (
          <span key={key}>
            <i
              aria-hidden="true"
              style={{ background: GRAPH_PALETTE[categoryIndex(key)] }}
            />
            {key}
          </span>
        ))}
      </div>
      <p className="knowledge-graph-hint">
        Size shows relation count. Drag the background to orbit; drag a node to
        pin it. Use the record list for keyboard access.
      </p>
      {data.next_cursor && (
        <button
          type="button"
          className="ghost-button"
          onClick={loadMore}
          disabled={busy}
        >
          Load more records
        </button>
      )}
      {variant !== "selector" && (
        <KnowledgeGraphActivity
          api={api}
          onEvents={receiveActivity}
          onReset={clearActivity}
          motion={motion}
        />
      )}
      {activityNotice && (
        <p className="knowledge-graph-hint">
          {activityNotice} Expand a node to load its neighborhood.
        </p>
      )}
      <details className="knowledge-graph-list">
        <summary>Browse {shown.nodes.length} records</summary>
        <ul>
          {shown.nodes.map((node) => (
            <li key={node.id}>
              <button
                type="button"
                aria-pressed={selectedId === node.id}
                onClick={() => {
                  setSelectedId(node.id);
                  scene.current?.focus(node.id);
                  onSelect?.(node);
                }}
              >
                {node.title || node.id}
                <span>
                  {categoryKey(node, mode)} · {node.degree_complete ? "" : "≥ "}
                  {node.degree} relations
                </span>
              </button>
            </li>
          ))}
        </ul>
      </details>
    </div>
  );
}
