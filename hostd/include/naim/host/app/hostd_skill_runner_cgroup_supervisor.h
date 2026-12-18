#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "naim/state/models.h"

namespace naim::hostd {

struct SkillRunnerTarget {
  std::string container;
  int host_port = 0;
};

// The host operations of the supervisor, so tests can replace them.
struct SkillRunnerCgroupProbe {
  // The start time of a running container, or nothing when it does not run.
  std::function<std::optional<std::string>(const std::string& container)> started_at;
  // `cgroup` of GET /v1/health, or nothing when the runner does not answer.
  std::function<std::optional<bool>(int host_port)> cgroup_ready;
  // Runs the cgroup helper. Returns the error, or nothing on success.
  std::function<std::optional<std::string>(const std::string& container)> delegate;
  std::function<std::int64_t()> now_seconds;
};

// Docker makes a new container cgroup, owned by root, each time it starts a
// container. hostd delegates it again from its periodic observation when the
// container start time changed or the runner reports `cgroup:false`, at most
// once per kRetryIntervalSeconds for each container. A record file in the
// hostd state root keeps the last attempt between the hostd runs.
class HostdSkillRunnerCgroupSupervisor final {
 public:
  static constexpr std::int64_t kRetryIntervalSeconds = 30;

  static std::vector<SkillRunnerTarget> Targets(const std::vector<naim::DesiredState>& states,
                                                const std::string& node_name);
  // Returns one message for each container whose last delegation failed.
  static std::vector<std::string> Supervise(const std::vector<SkillRunnerTarget>& targets,
                                            const std::filesystem::path& record_path,
                                            const SkillRunnerCgroupProbe& probe);
};

}  // namespace naim::hostd
