#include "naim/control/campus/campus_snapshot_builder.h"

#include <algorithm>
#include <optional>

#include "naim/control/infra/alarm_levels.h"

namespace naim::controller {

using nlohmann::json;

CampusSnapshot CampusSnapshotBuilder::Build(const std::string& db_path,
                                            int stale_after_seconds) const {
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto planes = store.LoadPlanes();
  const auto desired_states = store.LoadDesiredStates();
  StatusMap statuses;
  const auto nodes = CollectNodes(store, desired_states, stale_after_seconds, &statuses);

  std::map<std::string, const naim::DesiredState*> desired_by_plane;
  for (const auto& state : desired_states) {
    desired_by_plane[state.plane_name] = &state;
  }

  CampusSnapshot snapshot;
  std::vector<CampusEntry> plane_entries;
  std::map<std::string, CampusGroupView> districts;
  std::map<std::string, CampusGroupView> plants;
  CampusGroupView site;
  for (const auto& plane : planes) {
    const auto desired = desired_by_plane.find(plane.name);
    CampusPlaneSummary summary;
    plane_entries.push_back(BuildPlaneEntry(
        plane, desired == desired_by_plane.end() ? nullptr : desired->second, nodes, statuses,
        &summary));
    auto& district = districts[summary.district];
    ++district.planes;
    ++district.statuses[summary.status];
    district.names.insert(summary.plants.begin(), summary.plants.end());
    ++site.planes;
    ++site.statuses[summary.status];
    if (summary.office.has_value()) {
      AddOffice(&district.office, *summary.office);
      AddOffice(&site.office, *summary.office);
      AddInbox(plane.name, summary.district, *summary.office, &snapshot);
    }
    for (const auto& pool : summary.plants) {
      ++plants[pool].planes;
      plants[pool].names.insert(summary.district);
    }
  }

  for (const auto& [name, view] : districts) {
    snapshot.entries.push_back(BuildDistrictEntry(name, view));
  }
  std::map<std::string, std::vector<std::string>> nodes_by_pool;
  for (const auto& [name, node] : nodes) {
    nodes_by_pool[node.pool].push_back(name);
  }
  for (const auto& [pool, members] : nodes_by_pool) {
    const auto view = plants.find(pool);
    snapshot.entries.push_back(BuildPlantEntry(pool, members, nodes,
                                               view == plants.end() ? nullptr : &view->second));
  }
  for (auto& entry : plane_entries) {
    snapshot.entries.push_back(std::move(entry));
  }

  int gpus = 0;
  int hot_nodes = 0;
  int offline_nodes = 0;
  for (const auto& [name, node] : nodes) {
    gpus += node.gpu_count;
    hot_nodes += node.hot ? 1 : 0;
    offline_nodes += node.offline ? 1 : 0;
  }
  snapshot.totals = json{{"planes", site.planes},
                         {"districts", districts.size()},
                         {"plants", nodes_by_pool.size()},
                         {"nodes", nodes.size()},
                         {"gpus", gpus},
                         {"hot_nodes", hot_nodes},
                         {"offline_nodes", offline_nodes},
                         {"statuses", site.statuses}};
  WriteOffice(site.office, &snapshot.totals);
  return snapshot;
}

CampusSnapshotBuilder::NodeMap CampusSnapshotBuilder::CollectNodes(
    naim::ControllerStore& store, const std::vector<naim::DesiredState>& desired_states,
    int stale_after_seconds, StatusMap* statuses) const {
  NodeMap nodes;
  for (const auto& host : store.LoadRegisteredHosts(std::nullopt)) {
    nodes[host.node_name].pool = host.pool;
  }
  for (const auto& state : desired_states) {
    for (const auto& instance : state.instances) {
      if (!instance.node_name.empty()) {
        nodes.try_emplace(instance.node_name);
      }
    }
  }
  for (const auto& observation : store.LoadHostObservations(std::nullopt)) {
    auto& node = nodes[observation.node_name];
    node.health = runtime_support_service_.HealthFromAge(
        runtime_support_service_.HeartbeatAgeSeconds(observation.heartbeat_at),
        stale_after_seconds);
    node.apply_failed = observation.status == naim::HostObservationStatus::Failed;
    node.observed_plane = observation.plane_name;
    AddGpuTelemetry(observation, &node);
    // A stale node does not tell the present state of its instances.
    if (node.health != "online") {
      continue;
    }
    for (auto& status : runtime_support_service_.ParseInstanceRuntimeStatuses(observation)) {
      const auto key = std::make_pair(status.plane_name, status.instance_name);
      (*statuses)[key] = std::move(status);
    }
  }
  const auto availability_overrides = runtime_support_service_.BuildAvailabilityOverrideMap(
      store.LoadNodeAvailabilityOverrides(std::nullopt));
  for (auto& [name, node] : nodes) {
    if (node.pool.empty()) {
      node.pool = name;
    }
    node.availability = naim::ToString(
        runtime_support_service_.ResolveNodeAvailability(availability_overrides, name));
    node.offline = node.health != "online" || node.availability == "unavailable";
  }
  return nodes;
}

void CampusSnapshotBuilder::AddGpuTelemetry(const naim::HostObservation& observation,
                                            CampusNodeView* node) const {
  const auto gpu = runtime_support_service_.ParseGpuTelemetry(observation);
  if (!gpu.has_value()) {
    return;
  }
  for (const auto& device : gpu->devices) {
    const std::optional<int> temperature =
        device.temperature_available ? std::optional<int>(device.temperature_c) : std::nullopt;
    node->gpus.push_back(json{
        {"device", device.gpu_device},
        {"utilization_pct", device.gpu_utilization_pct},
        {"temperature_c", temperature.has_value() ? json(*temperature) : json(nullptr)},
        {"used_vram_mb", device.used_vram_mb},
        {"total_vram_mb", device.total_vram_mb},
    });
    ++node->gpu_count;
    node->utilization_sum += device.gpu_utilization_pct;
    if (temperature.has_value()) {
      node->max_temperature_c =
          std::max(node->max_temperature_c.value_or(*temperature), *temperature);
      node->hot = node->hot || *temperature >= AlarmLevels::kTemperatureC;
    }
  }
}

CampusEntry CampusSnapshotBuilder::BuildPlaneEntry(const naim::PlaneRecord& plane,
                                                   const naim::DesiredState* desired,
                                                   const NodeMap& nodes,
                                                   const StatusMap& statuses,
                                                   CampusPlaneSummary* summary) const {
  summary->district =
      desired == nullptr || desired->district.empty() ? kOtherDistrict : desired->district;
  CampusPlaneFacts facts;
  facts.state = plane.state;
  facts.generation = plane.generation;
  facts.applied_generation = plane.applied_generation;
  std::set<std::string> plane_nodes;
  int expected = 0;
  int reported = 0;
  int ready = 0;
  if (desired != nullptr) {
    for (const auto& instance : desired->instances) {
      ++expected;
      if (!instance.node_name.empty()) {
        plane_nodes.insert(instance.node_name);
      }
      const auto status = statuses.find({plane.name, instance.name});
      if (status == statuses.end()) {
        continue;
      }
      ++reported;
      if (status->second.ready) {
        ++ready;
      } else if (status_policy_.IsFailedPhase(status->second.runtime_phase)) {
        facts.failed_instances.push_back(instance.name);
      } else {
        facts.starting_instances.push_back(instance.name);
      }
      if (instance.role == naim::InstanceRole::Office && status->second.office.has_value()) {
        summary->office = status->second.office;
      }
    }
  }
  for (const auto& node_name : plane_nodes) {
    const auto& node = nodes.at(node_name);
    summary->plants.insert(node.pool);
    if (node.offline) {
      facts.offline_nodes.push_back(node_name);
    } else if (node.apply_failed && node.observed_plane == plane.name) {
      facts.failed_apply_nodes.push_back(node_name);
    }
    if (node.hot) {
      facts.hot_nodes.push_back(node_name);
    }
  }
  const auto status = status_policy_.Evaluate(facts);
  summary->status = status.status;
  const auto& office = summary->office;
  return CampusEntry{
      "plane", plane.name,
      json{
          {"name", plane.name},
          {"district", summary->district},
          {"parent", desired == nullptr || desired->parent_plane.empty()
                         ? json(nullptr)
                         : json(desired->parent_plane)},
          {"state", plane.state},
          {"status", status.status},
          {"reasons", status.reasons},
          {"generation", plane.generation},
          {"applied_generation", plane.applied_generation},
          {"nodes", Sorted(plane_nodes)},
          {"plants", Sorted(summary->plants)},
          {"instances", {{"expected", expected}, {"reported", reported}, {"ready", ready}}},
          {"office", office.has_value() ? OfficeJson(*office) : json(nullptr)},
          {"needs", office.has_value() ? office->pending_approvals + office->open_questions : 0},
      }};
}

CampusEntry CampusSnapshotBuilder::BuildDistrictEntry(const std::string& name,
                                                      const CampusGroupView& view) {
  json value{{"name", name},
             {"planes", view.planes},
             {"statuses", view.statuses},
             {"plants", Sorted(view.names)}};
  WriteOffice(view.office, &value);
  return CampusEntry{"district", name, std::move(value)};
}

CampusEntry CampusSnapshotBuilder::BuildPlantEntry(const std::string& pool,
                                                   const std::vector<std::string>& members,
                                                   const NodeMap& nodes,
                                                   const CampusGroupView* view) {
  json node_items = json::array();
  int gpu_count = 0;
  int utilization_sum = 0;
  int hot_nodes = 0;
  int offline_nodes = 0;
  std::optional<int> max_temperature_c;
  for (const auto& name : members) {
    const auto& node = nodes.at(name);
    node_items.push_back(json{{"name", name},
                              {"health", node.health},
                              {"availability", node.availability},
                              {"offline", node.offline},
                              {"hot", node.hot},
                              {"gpus", node.gpus}});
    gpu_count += node.gpu_count;
    utilization_sum += node.utilization_sum;
    hot_nodes += node.hot ? 1 : 0;
    offline_nodes += node.offline ? 1 : 0;
    if (node.max_temperature_c.has_value()) {
      max_temperature_c =
          std::max(max_temperature_c.value_or(*node.max_temperature_c), *node.max_temperature_c);
    }
  }
  return CampusEntry{
      "plant", pool,
      json{
          {"name", pool},
          {"nodes", std::move(node_items)},
          {"node_count", members.size()},
          {"gpu_count", gpu_count},
          {"load_pct", gpu_count == 0 ? 0 : utilization_sum / gpu_count},
          {"max_temperature_c",
           max_temperature_c.has_value() ? json(*max_temperature_c) : json(nullptr)},
          {"hot_nodes", hot_nodes},
          {"offline_nodes", offline_nodes},
          {"planes", view == nullptr ? 0 : view->planes},
          {"districts", view == nullptr ? std::vector<std::string>{} : Sorted(view->names)},
      }};
}

void CampusSnapshotBuilder::AddOffice(CampusOfficeCounts* counts,
                                      const naim::OfficeRuntimeSummary& office) {
  counts->agents += office.agents;
  counts->working += office.working;
  counts->waiting += office.waiting;
  counts->idle += office.idle;
  counts->pending_approvals += office.pending_approvals;
  counts->open_questions += office.open_questions;
}

void CampusSnapshotBuilder::WriteOffice(const CampusOfficeCounts& counts, json* value) {
  (*value)["agents"] = counts.agents;
  (*value)["working"] = counts.working;
  (*value)["waiting"] = counts.waiting;
  (*value)["idle"] = counts.idle;
  (*value)["pending_approvals"] = counts.pending_approvals;
  (*value)["open_questions"] = counts.open_questions;
  (*value)["needs"] = counts.pending_approvals + counts.open_questions;
}

void CampusSnapshotBuilder::AddInbox(const std::string& plane, const std::string& district,
                                     const naim::OfficeRuntimeSummary& office,
                                     CampusSnapshot* snapshot) {
  if (office.pending_approvals + office.open_questions <= 0) {
    return;
  }
  for (const auto& item : office.inbox) {
    auto arguments = json::parse(item.arguments_json, nullptr, false);
    snapshot->inbox.push_back(json{{"plane", plane},
                                   {"district", district},
                                   {"kind", item.kind},
                                   {"id", item.id},
                                   {"approval_kind", item.approval_kind},
                                   {"tool", item.tool},
                                   {"risk", item.risk},
                                   {"arguments", arguments.is_object() ? arguments : json::object()},
                                   {"text", item.text},
                                   {"goal_id", item.goal_id},
                                   {"goal", item.goal},
                                   {"created_at", item.created_at}});
  }
  snapshot->inbox_planes.push_back(json{{"plane", plane},
                                        {"district", district},
                                        {"pending_approvals", office.pending_approvals},
                                        {"open_questions", office.open_questions},
                                        {"shown", office.inbox.size()}});
}

json CampusSnapshotBuilder::OfficeJson(const naim::OfficeRuntimeSummary& office) {
  return json{{"agents", office.agents},
              {"working", office.working},
              {"waiting", office.waiting},
              {"idle", office.idle},
              {"stopped", office.stopped},
              {"pending_approvals", office.pending_approvals},
              {"open_questions", office.open_questions},
              {"active_goals", office.active_goals}};
}

std::vector<std::string> CampusSnapshotBuilder::Sorted(const std::set<std::string>& values) {
  return {values.begin(), values.end()};
}

}  // namespace naim::controller
