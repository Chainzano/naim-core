#include <chrono>
#include <filesystem>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "naim/host/app/hostd_skill_runner_cgroup_supervisor.h"

namespace {

namespace fs = std::filesystem;
using naim::hostd::HostdSkillRunnerCgroupSupervisor;
using naim::hostd::SkillRunnerCgroupProbe;
using naim::hostd::SkillRunnerTarget;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

struct FakeHost {
  std::map<std::string, std::string> started;
  std::optional<bool> ready = true;
  std::optional<std::string> error;
  std::int64_t now = 1000;
  std::vector<std::string> delegated;

  SkillRunnerCgroupProbe Probe() {
    SkillRunnerCgroupProbe probe;
    probe.started_at = [this](const std::string& container) -> std::optional<std::string> {
      const auto it = started.find(container);
      if (it == started.end()) return std::nullopt;
      return it->second;
    };
    probe.cgroup_ready = [this](int) { return ready; };
    probe.delegate = [this](const std::string& container) {
      delegated.push_back(container);
      return error;
    };
    probe.now_seconds = [this] { return now; };
    return probe;
  }
};

}  // namespace

int hostd_skill_runner_cgroup_supervisor_tests() {
  {
    naim::DesiredState state;
    state.plane_name = "alpha";
    naim::InstanceSpec runner;
    runner.name = "skill-runner-alpha";
    runner.role = naim::InstanceRole::SkillRunner;
    runner.node_name = "buildhost";
    runner.published_ports.push_back(naim::PublishedPort{"127.0.0.1", 23123, 18140});
    state.instances.push_back(runner);
    naim::InstanceSpec skills = runner;
    skills.name = "skills-alpha";
    skills.role = naim::InstanceRole::Skills;
    state.instances.push_back(skills);
    naim::InstanceSpec other_node = runner;
    other_node.node_name = "store01";
    state.instances.push_back(other_node);
    const auto targets = HostdSkillRunnerCgroupSupervisor::Targets({state}, "buildhost");
    Expect(targets.size() == 1 &&
               targets.front().container == "naim-alpha-buildhost-skill-runner-alpha-1" &&
               targets.front().host_port == 23123,
           "only the skill runners of this node are supervised");
    std::cout << "ok: skill-runner-cgroup-targets" << '\n';
  }
  {
    const auto root = fs::temp_directory_path() /
                      ("naim-skill-runner-cgroup-" +
                       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto record = root / "skill-runner-cgroups.json";
    const std::vector<SkillRunnerTarget> targets = {{"runner-a", 23001}, {"runner-b", 23002}};
    FakeHost host;
    host.started = {{"runner-a", "2026-11-26T10:00:00Z"}};
    // A container that runs and has no record is delegated; a stopped one is not.
    auto problems = HostdSkillRunnerCgroupSupervisor::Supervise(targets, record, host.Probe());
    Expect(problems.empty() && host.delegated == std::vector<std::string>{"runner-a"},
           "a new container must be delegated once");
    // The same start and a ready cgroup need nothing.
    host.now += 100;
    HostdSkillRunnerCgroupSupervisor::Supervise(targets, record, host.Probe());
    Expect(host.delegated.size() == 1, "a delegated container must not be delegated again");
    // A restart changes the start time.
    host.started["runner-a"] = "2026-11-26T11:00:00Z";
    host.now += 100;
    HostdSkillRunnerCgroupSupervisor::Supervise(targets, record, host.Probe());
    Expect(host.delegated.size() == 2, "a restarted container must be delegated again");
    // The runner reports cgroup:false, but the last attempt was less than 30 s ago.
    host.ready = false;
    host.now += 10;
    HostdSkillRunnerCgroupSupervisor::Supervise(targets, record, host.Probe());
    Expect(host.delegated.size() == 2, "delegation must wait 30 s between attempts");
    host.now += HostdSkillRunnerCgroupSupervisor::kRetryIntervalSeconds;
    host.error = "helper exit 1: not confined";
    problems = HostdSkillRunnerCgroupSupervisor::Supervise(targets, record, host.Probe());
    Expect(host.delegated.size() == 3 && problems.size() == 1 &&
               problems.front().find("runner-a: helper exit 1") != std::string::npos,
           "a failed delegation must be reported");
    // The failure stays reported until the next attempt, without a new attempt.
    host.now += 5;
    problems = HostdSkillRunnerCgroupSupervisor::Supervise(targets, record, host.Probe());
    Expect(host.delegated.size() == 3 && problems.size() == 1,
           "the last failure must stay in the observed state");
    // An unknown health answer alone does not start a delegation.
    host.ready = std::nullopt;
    host.error.reset();
    host.now += 100;
    problems = HostdSkillRunnerCgroupSupervisor::Supervise(targets, record, host.Probe());
    Expect(host.delegated.size() == 3 && problems.size() == 1,
           "a runner that does not answer is not delegated again");
    fs::remove_all(root);
    std::cout << "ok: skill-runner-cgroup-redelegation" << '\n';
  }
  return 0;
}
