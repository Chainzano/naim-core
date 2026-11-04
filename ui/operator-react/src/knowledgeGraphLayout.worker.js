import {
  forceSimulation,
  forceLink,
  forceManyBody,
  forceCollide,
  forceCenter,
} from "d3-force-3d";
import { nodeRadius, seedPosition } from "./knowledgeGraphModel.js";

self.onmessage = ({ data: { sequence, nodes, edges, previous = {} } }) => {
  try {
    const positions = nodes.map((node) => ({
      ...node,
      ...(previous[node.id] || seedPosition(node.id)),
    }));
    const links = edges
      .filter((edge) => edge.source !== edge.target)
      .map((edge) => ({ source: edge.source, target: edge.target }));
    const simulation = forceSimulation(positions, 3)
      .stop()
      .force(
        "link",
        forceLink(links)
          .id((node) => node.id)
          .distance(65)
          .strength(0.14),
      )
      .force("charge", forceManyBody().strength(-170).distanceMax(600))
      .force(
        "collision",
        forceCollide((node) => nodeRadius(node.degree) + 7).iterations(2),
      )
      .force("center", forceCenter());
    const ticks = nodes.length > 2000 ? 100 : 180;
    simulation.tick(ticks);
    self.postMessage({
      sequence,
      positions: positions.map(({ id, x, y, z, fx, fy, fz }) => ({
        id,
        x,
        y,
        z,
        fx,
        fy,
        fz,
      })),
    });
  } catch (error) {
    self.postMessage({ sequence, error: error.message });
  }
};
