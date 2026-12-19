#include "naim/host/agent/node_agent.h"

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <utility>

#include "naim/host/agent/node_lock.h"
#include "naim/host/agent/node_telemetry.h"
#include "naim/host/agent/stoppable_wait.h"
#include "naim/host/app/command_time_limit.h"
#include "naim/host/cli/hostd_command_line.h"
#include "naim/host/observation/hostd_observation_service.h"
#include "naim/host/peer/hostd_peer_service.h"
#include "naim/host/state_apply/hostd_assignment_service.h"

namespace naim::hostd {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

NodeAgent::NodeAgent(NaimNodeConfig node)
    : node_(std::move(node)),
      update_marker_(std::filesystem::path(node_.state_root) / "control" /
                     ("hostd-self-update-scheduled-" + node_.node_name)) {
  if (node_.node_name.empty()) {
    throw std::runtime_error("the node has no name");
  }
  if (node_.controller_url.empty() || !node_.host_private_key) {
    throw std::runtime_error("the node needs the address of the control node and its own key");
  }
}

void NodeAgent::Run(std::stop_token stop) {
  const auto lock = NodeLock::TryAcquire(std::filesystem::path(node_.state_root) /
                                         node_.node_name / "hostd-supervisor.lock");
  if (!lock) {
    throw std::runtime_error("another agent works for the node " + node_.node_name);
  }
  std::error_code ignored;
  std::filesystem::remove(update_marker_, ignored);
  std::cout << "node=" << node_.node_name << "\ncontroller=" << node_.controller_url << "\n";

  // After a restart of the computer the containers have empty disks. Correct
  // this before the first report, so the control node sees the real state.
  Restore(HostStateRestorePhase::Start);
  // The first report can register the node. No other client starts before it.
  const bool reported = Report();
  if (node_.onboarding_key_file && !std::filesystem::exists(*node_.onboarding_key_file)) {
    node_.onboarding_key.reset();
    node_.onboarding_key_file.reset();
  }

  HostdPeerService peers(node_);
  peers.Start();
  std::jthread reports([&](std::stop_token end) { RepeatReport(end, reported); });
  std::jthread telemetry(
      [&](std::stop_token end) { NodeTelemetry(services_.backends(), node_).Run(end); });

  const auto trim_interval =
      std::chrono::seconds(std::max(300, node_.managed_disk_trim_interval_sec));
  auto next_trim = Clock::now() + std::min<Clock::duration>(trim_interval, 5min);
  auto next_check = Clock::now() + 60s;
  // The trim and the check work on the disks of planes, so they do not run
  // together with an assignment.
  do {
    if (node_.managed_disk_trim_interval_sec > 0 && Clock::now() >= next_trim) {
      next_trim = Clock::now() + (TrimDisks() ? trim_interval : 600s);
    }
    if (Clock::now() >= next_check) {
      Restore(HostStateRestorePhase::Check);
      next_check = Clock::now() + 60s;
    }
    DoAssignments();
    if (std::filesystem::remove(update_marker_, ignored)) {
      std::cout << "The update of this program starts. Waiting for the stop.\n";
      reports.request_stop();
      telemetry.request_stop();
      peers.Stop();
      StoppableWait::For(stop, 5min);
      return;
    }
  } while (StoppableWait::For(stop, 2s));
}

template <typename Step>
bool NodeAgent::Try(const char* name, const Step& step) {
  try {
    step();
    return true;
  } catch (const std::exception& error) {
    std::cerr << name << " failed: " << error.what() << "\n";
    return false;
  }
}

bool NodeAgent::Report() const {
  return Try("report of the node", [&] {
    const CommandTimeLimit limit(120s);
    services_.observations().ReportLocalObservedState(
        node_.db_path, node_.controller_url, node_.host_private_key, node_.controller_fingerprint,
        node_.onboarding_key, node_.onboarding_key_file, node_.node_name, node_.storage_root,
        node_.state_root, node_.roles);
  });
}

void NodeAgent::RepeatReport(std::stop_token stop, bool reported) const {
  const auto interval = std::chrono::seconds(std::max(1, node_.inventory_scan_interval_sec));
  while (StoppableWait::For(stop, reported ? interval : 10s)) {
    reported = Report();
  }
}

bool NodeAgent::Restore(const HostStateRestorePhase phase) const {
  return Try("restoration of the disks and the network guards", [&] {
    // A mount can check a large file system first.
    const CommandTimeLimit limit(15min);
    services_.observations().RestoreLocalHostState(
        node_.db_path, node_.controller_url, node_.host_private_key, node_.controller_fingerprint,
        node_.onboarding_key, node_.onboarding_key_file, node_.node_name, node_.storage_root,
        node_.runtime_root, node_.state_root, phase);
  });
}

bool NodeAgent::TrimDisks() const {
  return Try("trim of the disks", [&] {
    if (services_.assignments().TrimManagedDisks(node_.runtime_root).value("failed", 0U) > 0U) {
      throw std::runtime_error("one or more disks have errors");
    }
  });
}

void NodeAgent::DoAssignments() const {
  Try("assignment", [&] {
    services_.assignments().ApplyNextAssignment(
        node_.db_path, node_.controller_url, node_.host_private_key, node_.controller_fingerprint,
        node_.onboarding_key, node_.onboarding_key_file, node_.hostd_compose_file, node_.node_name,
        node_.storage_root, node_.runtime_root, node_.state_root,
        HostdCommandLine::ResolveComposeMode(node_.compose_mode));
  });
}

}  // namespace naim::hostd
