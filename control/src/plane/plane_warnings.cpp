#include "naim/control/plane/plane_warnings.h"

#include <algorithm>

namespace naim::controller {

using nlohmann::json;

json PlaneWarnings::Of(const std::optional<naim::DesiredState>& stored,
                       const naim::DesiredState& next, const json& next_v2) {
  json warnings = json::array();
  if (stored.has_value()) {
    AddDetachedData(&warnings, *stored, next);
  }
  // A field with null has no value. A merge patch leaves such fields out.
  auto fields = json::object();
  fields.merge_patch(next_v2);
  AddRuntimeAdvice(&warnings, fields);
  AddApplicationAdvice(&warnings, fields);
  return warnings;
}

void PlaneWarnings::AddDetachedData(json* warnings, const naim::DesiredState& stored,
                                    const naim::DesiredState& next) {
  for (const auto& disk : stored.disks) {
    const auto owner = DataOwner(stored, disk);
    if (owner.empty() ||
        std::ranges::any_of(next.disks, [&](const naim::DiskSpec& other) {
          return other.name == disk.name && other.node_name == disk.node_name;
        })) {
      continue;
    }
    const auto moved = std::ranges::find(next.disks, disk.name, &naim::DiskSpec::name);
    if (moved == next.disks.end()) {
      Add(warnings, "data_not_used",
          owner + " will not run. The plane does not use its stored data after the next start. "
                  "The disk stays on the node " + disk.node_name + ".",
          true);
    } else {
      Add(warnings, "data_stays_on_node",
          owner + " moves from the node " + disk.node_name + " to the node " + moved->node_name +
              ". It starts there without its stored data. The old disk stays on the node " +
              disk.node_name + ".",
          true);
    }
  }
}

std::string PlaneWarnings::DataOwner(const naim::DesiredState& state,
                                     const naim::DiskSpec& disk) {
  switch (disk.kind) {
    case naim::DiskKind::SkillsPrivate:
      return "The Skills service";
    case naim::DiskKind::OfficePrivate:
      return "The office";
    case naim::DiskKind::BrowsingPrivate:
      return "The web gateway";
    case naim::DiskKind::AppPrivate:
      return "The application " + disk.owner_name;
    case naim::DiskKind::WorkerPrivate:
      // The worker of an llm plane has only files that it makes again.
      return state.plane_mode == naim::PlaneMode::Compute ? "The worker " + disk.owner_name : "";
    default:
      return "";
  }
}

void PlaneWarnings::AddRuntimeAdvice(json* warnings, const json& next_v2) {
  const auto runtime = next_v2.value("runtime", json::object());
  if (runtime.value("engine", "") == "vllm" &&
      runtime.value("quantization", "").contains("fp8") &&
      runtime.value("vllm_tuned_config_folder", "").empty()) {
    Add(warnings, "no_tuned_config",
        "A vLLM FP8 MoE plane should use a tuned config folder that was made on the target GPU.");
  }
  const auto knowledge = next_v2.value("knowledge", json::object());
  if (knowledge.value("enabled", false) &&
      knowledge.value("selected_knowledge_ids", json::array()).empty()) {
    Add(warnings, "no_knowledge_selected", "Knowledge is on, but no record is selected.");
  }
  const auto worker = next_v2.value("worker", json::object());
  if (next_v2.value("plane_mode", "") == "compute" &&
      (worker.value("image", "").empty() || !worker.contains("start"))) {
    Add(warnings, "no_worker_program",
        "A compute plane usually needs a worker image and a worker start command.");
  }
}

void PlaneWarnings::AddApplicationAdvice(json* warnings, const json& next_v2) {
  const bool list = next_v2.contains("apps");
  const auto apps = list                      ? next_v2.at("apps")
                    : next_v2.contains("app") ? json::array({next_v2.at("app")})
                                              : json::array();
  bool primary = false;
  for (const auto& app : apps) {
    if (!app.value("enabled", true)) {
      continue;
    }
    primary = primary || app.value("primary", false);
    if (!app.contains("start")) {
      Add(warnings, "no_start_command",
          "Application " + app.value("name", "app") +
              " has no start command. The container uses the command of its image.");
    }
  }
  if (list && !primary) {
    Add(warnings, "no_primary_application",
        "The plane has more applications, but no primary application that runs.");
  }
}

void PlaneWarnings::Add(json* warnings, const std::string& code, const std::string& message,
                        bool detaches_data) {
  warnings->push_back({{"code", code}, {"message", message}, {"detaches_data", detaches_data}});
}

}  // namespace naim::controller
