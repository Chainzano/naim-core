// A campus at full scale for the operator UI tests: 12 districts, 2,081
// planes, 32 plants of 40 servers. Each district runs on 3 plants (the next
// district takes the next 3); DemoApp AI also has P-14. Plant P-14 is hot, so its
// planes are slow. Plant P-21 has one offline server.
const DISTRICTS = [
  ["SampleApp", 247], ["DemoApp AI", 253], ["LX Polygraph", 160], ["Maglev", 186], ["CASI", 180], ["DemoExchange", 173],
  ["RaccoonLine", 138], ["Sentinel", 122], ["tenant-acme", 167], ["tenant-nordbank", 189], ["tenant-medlab", 141], ["sandbox", 125],
];
const PLANT_COUNT = 32;
const PLANTS_PER_DISTRICT = 3;
const NODES_PER_PLANT = 40;
const HOT_PLANT = "P-14";

function random(seed) {
  let value = seed;
  return () => {
    value = (value * 1103515245 + 12345) % 2147483648;
    return value / 2147483648;
  };
}

function slug(text) {
  return text.toLowerCase().replace(/[^a-z0-9]+/g, "-");
}

const plantName = (index) => `P-${String(index + 1).padStart(2, "0")}`;

export function buildCampus() {
  const next = random(7);
  const planes = [];
  let index = 0;
  for (const [districtIndex, [district, count]] of DISTRICTS.entries()) {
    for (let number = 0; number < count; number += 1, index += 1) {
      const own = (districtIndex * PLANTS_PER_DISTRICT + Math.floor(next() * PLANTS_PER_DISTRICT)) % PLANT_COUNT;
      const plant = district === "DemoApp AI" && number < 136 ? HOT_PLANT : plantName(own);
      const node = `${slug(plant)}-n${String(1 + Math.floor(next() * NODES_PER_PLANT)).padStart(2, "0")}`;
      const agents = 10 + Math.floor(next() * 150);
      const working = Math.floor(agents * (0.3 + next() * 0.5));
      const approvals = index % 10 === 3 ? 1 + Math.floor(next() * 3) : 0;
      const questions = index % 17 === 5 ? 1 : 0;
      let status = "ok";
      const reasons = [];
      if (plant === HOT_PLANT) {
        status = "slow";
        reasons.push(`hot_node:${node}`);
      } else if (district === "tenant-nordbank" && number < 15) {
        status = "alarm";
        reasons.push(number % 2 ? `instance_failed:infer-${number}` : `node_offline:${node}`);
      } else if (index % 19 === 0) {
        status = "stopped";
      } else if (index % 97 === 0) {
        status = "updating";
        reasons.push("generation:4/5");
      } else if (index % 89 === 0) {
        status = "starting";
        reasons.push(`instance_starting:worker-${number}`);
      }
      const office = status === "stopped" ? null : {
        agents, working, waiting: Math.floor((agents - working) / 3), idle: agents - working - Math.floor((agents - working) / 3),
        stopped: 0, pending_approvals: approvals, open_questions: questions, active_goals: 1 + (index % 4),
      };
      planes.push({
        name: `${slug(district)}-${["chat", "search", "ingest", "billing", "review", "docs", "alerts", "support"][number % 8]}-${number + 1}`,
        district, parent: null, state: status === "stopped" ? "stopped" : "running", status, reasons,
        generation: status === "updating" ? 5 : 4, applied_generation: 4, nodes: [node], plants: [plant],
        instances: { expected: 4, reported: status === "stopped" ? 0 : 4, ready: status === "ok" || status === "slow" ? 4 : 2 },
        office, needs: office ? approvals + questions : 0,
      });
    }
  }
  const plants = [];
  for (let plantIndex = 0; plantIndex < PLANT_COUNT; plantIndex += 1) {
    const name = plantName(plantIndex);
    const hot = name === HOT_PLANT;
    const nodes = [];
    for (let nodeIndex = 0; nodeIndex < NODES_PER_PLANT; nodeIndex += 1) {
      const nodeHot = hot && nodeIndex < 6;
      const offline = name === "P-21" && nodeIndex === 3;
      nodes.push({
        name: `${slug(name)}-n${String(nodeIndex + 1).padStart(2, "0")}`, health: offline ? "stale" : "online",
        availability: "active", offline, hot: nodeHot,
        gpus: [{ device: "0", utilization_pct: Math.floor(next() * 100), temperature_c: nodeHot ? 91 : 55 + Math.floor(next() * 20), used_vram_mb: 20000, total_vram_mb: 81920 }],
      });
    }
    const onPlant = planes.filter((plane) => plane.plants.includes(name));
    plants.push({
      name, nodes, node_count: NODES_PER_PLANT, gpu_count: NODES_PER_PLANT,
      load_pct: Math.round(nodes.reduce((sum, node) => sum + node.gpus[0].utilization_pct, 0) / NODES_PER_PLANT),
      max_temperature_c: hot ? 91 : 74, hot_nodes: nodes.filter((node) => node.hot).length,
      offline_nodes: nodes.filter((node) => node.offline).length, planes: onPlant.length,
      districts: [...new Set(onPlant.map((plane) => plane.district))].sort(),
    });
  }
  const districts = DISTRICTS.map(([name]) => {
    const members = planes.filter((plane) => plane.district === name);
    const statuses = {};
    const office = { agents: 0, working: 0, waiting: 0, idle: 0, pending_approvals: 0, open_questions: 0 };
    for (const plane of members) {
      statuses[plane.status] = (statuses[plane.status] || 0) + 1;
      for (const key of Object.keys(office)) office[key] += plane.office?.[key] || 0;
    }
    return {
      name, planes: members.length, statuses, plants: [...new Set(members.flatMap((plane) => plane.plants))].sort(),
      ...office, needs: office.pending_approvals + office.open_questions,
    };
  });
  const statuses = {};
  for (const plane of planes) statuses[plane.status] = (statuses[plane.status] || 0) + 1;
  const sum = (key) => districts.reduce((total, district) => total + district[key], 0);
  const totals = {
    planes: planes.length, districts: districts.length, plants: plants.length, nodes: PLANT_COUNT * NODES_PER_PLANT,
    gpus: PLANT_COUNT * NODES_PER_PLANT, hot_nodes: 6, offline_nodes: 1, statuses,
    agents: sum("agents"), working: sum("working"), waiting: sum("waiting"), idle: sum("idle"),
    pending_approvals: sum("pending_approvals"), open_questions: sum("open_questions"), needs: sum("needs"),
  };
  return {
    contract: "naim-campus/1", epoch: "fixture-epoch", revision: 1, full: true, totals, districts, plants, planes,
    removed: { districts: [], plants: [], planes: [] },
  };
}

const RULE_PATHS = ["/var/cache/models", "/var/tmp/old-runs", "/srv/exports"];
const QUESTIONS = ["Which data source must I use?", "May I restart the ingest queue?"];

// The inbox of the campus (GET /api/v1/campus/inbox) for the planes of the
// fixture: permits of a normal tool, of a high-risk tool and of new roles, and
// questions with two texts.
export function buildInbox(campus, district = "") {
  const items = [];
  const planes = [];
  let count = 0;
  for (const plane of campus.planes) {
    if (!plane.office || !(plane.needs > 0) || (district && plane.district !== district)) continue;
    for (let index = 0; index < plane.office.pending_approvals; index += 1, count += 1) {
      const role = count % 23 === 0;
      const normal = !role && count % 3 === 0;
      const tool = role ? "" : normal ? "service_restart" : "file_delete";
      const args = role ? {} : normal ? { service: "web" } : { path: RULE_PATHS[Math.floor(count / 3) % RULE_PATHS.length] };
      items.push({
        plane: plane.name, district: plane.district, kind: "approval", id: `approval-${index + 1}`,
        approval_kind: role ? "role" : "action", tool, risk: normal ? "normal" : "high", arguments: args,
        text: role ? "The orchestrator proposes the role auditor." : `agent-${index + 1} wants to run ${tool} ${JSON.stringify(args)}`,
        goal_id: "goal-1", goal: "", created_at: 1000 + count,
      });
    }
    for (let index = 0; index < plane.office.open_questions; index += 1, count += 1) {
      items.push({
        plane: plane.name, district: plane.district, kind: "question", id: `goal-${index + 1}`, approval_kind: "", tool: "",
        risk: "", arguments: {}, text: QUESTIONS[count % 2], goal_id: `goal-${index + 1}`, goal: "Check the reports of the night", created_at: 1000 + count,
      });
    }
    planes.push({
      plane: plane.name, district: plane.district, pending_approvals: plane.office.pending_approvals,
      open_questions: plane.office.open_questions, shown: plane.office.pending_approvals + plane.office.open_questions,
    });
  }
  return { contract: "naim-campus-inbox/1", items, planes };
}
