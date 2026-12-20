#include "naim/host/observation/hostd_observation_service.h"

#include <chrono>
#include <algorithm>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <thread>

#include "naim/host/app/command_time_limit.h"

namespace naim::hostd {

HostdObservationService::HostdObservationService(
    const IHostdBackendFactory& backend_factory,
    const IHostdObservationSupport& support)
    : backend_factory_(backend_factory),
      support_(support) {}

void HostdObservationService::ShowLocalState(
    const std::string& node_name,
    const std::string& state_root) const {
  support_.ShowLocalState(node_name, state_root);
}

void HostdObservationService::ShowRuntimeStatus(
    const std::string& node_name,
    const std::string& state_root) const {
  support_.ShowRuntimeStatus(node_name, state_root);
}

void HostdObservationService::ReportObservedState(
    HostdBackend& backend,
    const naim::HostObservation& observation,
    const std::string& source_label) const {
  backend.UpsertHostObservation(observation);
  support_.AppendHostdEvent(
      backend,
      "host-observation",
      "reported",
      source_label,
      nlohmann::json{
          {"status", naim::ToString(observation.status)},
          {"applied_generation",
           observation.applied_generation.has_value() ? nlohmann::json(*observation.applied_generation)
                                                      : nlohmann::json(nullptr)},
          {"last_assignment_id",
           observation.last_assignment_id.has_value() ? nlohmann::json(*observation.last_assignment_id)
                                                      : nlohmann::json(nullptr)},
      },
      observation.plane_name,
      observation.node_name,
      "",
      observation.last_assignment_id,
      std::nullopt,
      "info");

  std::cout << source_label << "\n";
  std::cout << "backend=hostd-control\n";
  std::cout << "node=" << observation.node_name << "\n";
  std::cout << "status=" << naim::ToString(observation.status) << "\n";
  if (!observation.plane_name.empty()) {
    std::cout << "plane=" << observation.plane_name << "\n";
  }
  if (observation.applied_generation.has_value()) {
    std::cout << "applied_generation=" << *observation.applied_generation << "\n";
  }
  if (observation.last_assignment_id.has_value()) {
    std::cout << "last_assignment_id=" << *observation.last_assignment_id << "\n";
  }
  if (!observation.status_message.empty()) {
    std::cout << "message=" << observation.status_message << "\n";
  }
}

nlohmann::json HostdObservationService::RestoreHostState(
    const std::optional<std::string>& db_path,
    const std::optional<std::string>& controller_url,
    const std::optional<std::string>& host_private_key_path,
    const std::optional<std::string>& controller_fingerprint,
    const std::optional<std::string>& onboarding_key,
    const std::optional<std::string>& onboarding_key_file,
    const std::string& node_name,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root,
    const std::string& state_root,
    const HostStateRestorePhase phase) const {
  std::unique_ptr<HostdBackend> backend;
  if (phase != HostStateRestorePhase::Storage) {
    backend = backend_factory_.CreateBackend(
        db_path,
        controller_url,
        host_private_key_path,
        controller_fingerprint,
        onboarding_key,
        onboarding_key_file,
        node_name,
        storage_root);
  }
  return support_.RestoreHostState(
      node_name, storage_root, runtime_root, state_root, phase, backend.get());
}

void HostdObservationService::RestoreLocalHostState(
    const std::optional<std::string>& db_path,
    const std::optional<std::string>& controller_url,
    const std::optional<std::string>& host_private_key_path,
    const std::optional<std::string>& controller_fingerprint,
    const std::optional<std::string>& onboarding_key,
    const std::optional<std::string>& onboarding_key_file,
    const std::string& node_name,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root,
    const std::string& state_root,
    const HostStateRestorePhase phase) const {
  const auto report = RestoreHostState(
      db_path, controller_url, host_private_key_path, controller_fingerprint, onboarding_key,
      onboarding_key_file, node_name, storage_root, runtime_root, state_root, phase);
  std::cout << report.dump() << "\n";
  const auto failures = report.find("failures");
  if (failures != report.end() && failures->is_array() && !failures->empty()) {
    for (const auto& failure : *failures) {
      std::cerr << "[hostd] host state restore: " << failure.get<std::string>() << "\n";
    }
    throw std::runtime_error("one or more parts of the host state could not be restored");
  }
}

void HostdObservationService::ReportLocalObservedState(
    const std::optional<std::string>& db_path,
    const std::optional<std::string>& controller_url,
    const std::optional<std::string>& host_private_key_path,
    const std::optional<std::string>& controller_fingerprint,
    const std::optional<std::string>& onboarding_key,
    const std::optional<std::string>& onboarding_key_file,
    const std::string& node_name,
    const std::string& storage_root,
    const std::string& state_root,
    const std::optional<std::vector<std::string>>& roles) const {
  auto backend = backend_factory_.CreateBackend(
      db_path,
      controller_url,
      host_private_key_path,
      controller_fingerprint,
      onboarding_key,
      onboarding_key_file,
      node_name,
      storage_root);
  std::string status_message = "manual heartbeat";
  std::vector<std::string> problems;
  try {
    problems = support_.SuperviseSkillRunnerCgroups(node_name, state_root);
  } catch (const std::exception& error) {
    problems.push_back(std::string("skill-runner cgroup supervision failed: ") + error.what());
  }
  for (const auto& problem : problems) {
    std::cerr << "[hostd] " << problem << "\n";
    status_message += "; " + problem;
  }
  auto observation = support_.BuildObservedStateSnapshot(
      node_name, storage_root, state_root, naim::HostObservationStatus::Idle, status_message);
  observation.roles = roles;
  // Without an answer of a command the state is not complete.
  CommandTimeLimit::Check();
  ReportObservedState(*backend, observation, "hostd report-observed-state");
}

}  // namespace naim::hostd
