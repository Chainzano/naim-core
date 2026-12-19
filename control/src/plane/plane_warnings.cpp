#include "naim/control/plane/plane_warnings.h"

#include <algorithm>

namespace naim::controller {

using nlohmann::json;

json PlaneWarnings::Of(const std::optional<naim::DesiredState>& stored,
                       const naim::DesiredState& next, const json& next_v2) {
  json warnings = json::array();
  if (stored.has_value()) {
    AddRemovedData(&warnings, *stored, next);
  }
  AddRuntimeAdvice(&warnings, next_v2);
  AddApplicationAdvice(&warnings, next_v2);
  return warnings;
}

void PlaneWarnings::AddRemovedData(json* warnings, const naim::DesiredState& stored,
                                   const naim::DesiredState& next) {
  const std::string loss = " The stored data goes away at the next start of the plane.";
  for (const auto& disk : stored.disks) {
    if (std::ranges::contains(next.disks, disk.name, &naim::DiskSpec::name)) {
      continue;
    }
    switch (disk.kind) {
      case naim::DiskKind::SkillsPrivate:
        Add(warnings, "skills_turned_off", "Skills are turned off." + loss, true);
        break;
      case naim::DiskKind::OfficePrivate:
        Add(warnings, "office_turned_off", "The office is turned off." + loss, true);
        break;
      case naim::DiskKind::BrowsingPrivate:
        Add(warnings, "webgateway_turned_off", "The web gateway is turned off." + loss, true);
        break;
      case naim::DiskKind::AppPrivate:
        Add(warnings, "application_removed",
            "Application " + disk.owner_name + " is removed or turned off." + loss, true);
        break;
      default:
        // The other disks have caches and files that the plane makes again.
        break;
    }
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
                        bool removes_data) {
  warnings->push_back({{"code", code}, {"message", message}, {"removes_data", removes_data}});
}

}  // namespace naim::controller
