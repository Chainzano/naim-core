#include "naim/host/app/hostd_skill_runner_cgroup_supervisor.h"

#include <fstream>
#include <system_error>

#include <nlohmann/json.hpp>

#include "naim/host/app/hostd_compose_runtime_support.h"

namespace naim::hostd {

namespace {

nlohmann::json ReadRecords(const std::filesystem::path& path) {
  std::ifstream input(path);
  if (!input) return nlohmann::json::object();
  auto records = nlohmann::json::parse(input, nullptr, false);
  return records.is_object() ? records : nlohmann::json::object();
}

void WriteRecords(const std::filesystem::path& path, const nlohmann::json& records) {
  std::error_code error;
  std::filesystem::create_directories(path.parent_path(), error);
  const auto temporary = path.string() + ".tmp";
  {
    std::ofstream output(temporary, std::ios::trunc);
    if (!output) return;
    output << records.dump();
  }
  std::filesystem::rename(temporary, path, error);
}

}  // namespace

std::vector<SkillRunnerTarget> HostdSkillRunnerCgroupSupervisor::Targets(
    const std::vector<naim::DesiredState>& states, const std::string& node_name) {
  std::vector<SkillRunnerTarget> targets;
  for (const auto& state : states) {
    for (const auto& instance : state.instances) {
      if (instance.role != naim::InstanceRole::SkillRunner || instance.node_name != node_name ||
          instance.published_ports.empty()) {
        continue;
      }
      targets.push_back({HostdComposeRuntimeSupport::ComposeContainerName(
                             state.plane_name, node_name, instance.name),
                         instance.published_ports.front().host_port});
    }
  }
  return targets;
}

std::vector<std::string> HostdSkillRunnerCgroupSupervisor::Supervise(
    const std::vector<SkillRunnerTarget>& targets, const std::filesystem::path& record_path,
    const SkillRunnerCgroupProbe& probe) {
  const auto records = ReadRecords(record_path);
  auto next = nlohmann::json::object();
  std::vector<std::string> problems;
  for (const auto& target : targets) {
    const auto started_at = probe.started_at(target.container);
    if (!started_at.has_value()) continue;
    auto record = records.contains(target.container) && records.at(target.container).is_object()
                      ? records.at(target.container)
                      : nlohmann::json::object();
    bool needed = record.value("started_at", std::string()) != *started_at;
    if (!needed) {
      const auto ready = probe.cgroup_ready(target.host_port);
      needed = ready.has_value() && !*ready;
    }
    const auto now = probe.now_seconds();
    if (needed && now - record.value("attempted_at", std::int64_t{0}) >= kRetryIntervalSeconds) {
      const auto error = probe.delegate(target.container);
      record = {{"started_at", *started_at},
                {"attempted_at", now},
                {"error", error.value_or(std::string())}};
    }
    const auto error = record.value("error", std::string());
    if (!error.empty()) {
      problems.push_back("skill-runner cgroup delegation failed for " + target.container + ": " +
                         error);
    }
    next[target.container] = std::move(record);
  }
  WriteRecords(record_path, next);
  return problems;
}

}  // namespace naim::hostd
