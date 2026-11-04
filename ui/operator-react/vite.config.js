import { defineConfig } from "vite";
import react from "@vitejs/plugin-react";

export default defineConfig({
  base: process.env.NAIM_WEB_UI_BASE_PATH || "/",
  plugins: [react()],
  server: {
    host: "0.0.0.0",
    port: 4173,
  },
  build: {
    // The entry budget is enforced separately. The lazy Three.js graph is 514 KiB.
    chunkSizeWarningLimit: 520,
    rollupOptions: {
      output: {
        codeSplitting: { groups: [
          { name: "three-core", test: /three\/build\/three\.core\.js$/, priority: 100 },
          { name(id) {
          if (id.includes("/node_modules/d3-")) return "d3";
          if (id.includes("/node_modules/@xyflow/") || id.includes("/node_modules/zustand/")) return "workflow-canvas";
          if (id.includes("/node_modules/three/examples/jsm/controls/")) return "graph-controls";
          if (id.includes("/node_modules/three/")) return "knowledge-graph";
          if (id.includes("/node_modules/recharts/") || id.includes("/node_modules/d3-")) {
            return "charts";
          }
          if (id.includes("/node_modules/@simplewebauthn/")) return "webauthn";
          if (id.includes("/node_modules/react/") || id.includes("/node_modules/react-dom/")) {
            return "react";
          }
          return null;
        } },
        ] },
      },
    },
  },
});
