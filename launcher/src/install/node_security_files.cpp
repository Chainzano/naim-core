#include "naim/install/install/node_security_files.h"

#include <fstream>
#include <stdexcept>
#include <utility>

#include "node_security_files_content.h"

namespace naim::launcher {

namespace {

using std::filesystem::perms;

constexpr perms kFileMode = perms::owner_read | perms::owner_write | perms::group_read |
                            perms::others_read;
constexpr perms kProgramMode =
    kFileMode | perms::owner_exec | perms::group_exec | perms::others_exec;

}  // namespace

NodeSecurityFiles::NodeSecurityFiles(const ProcessRunner& process_runner)
    : process_runner_(process_runner) {}

void NodeSecurityFiles::Install(const InstallLayout& layout, const bool load_profiles) const {
  const auto root = layout.systemd_dir.parent_path().parent_path().parent_path();
  if (root / "etc/systemd/system" != layout.systemd_dir) {
    return;
  }
  const bool load = load_profiles && std::filesystem::exists(root / "sys/module/apparmor");
  // It throws before a file changes.
  const auto parser = load ? AppArmorParser(root) : std::filesystem::path();

  const auto programs = root / "usr/lib/naim/security";
  Write(programs / "runtime-network.py", kRuntimeNetworkProgram, kProgramMode);
  Write(programs / "skill-runner-cgroup.py", kSkillRunnerCgroupProgram, kProgramMode);
  Write(root / "etc/naim/security/naim-skill-runner.seccomp.json", kSkillRunnerSeccomp, kFileMode);
  for (const auto& [name, content] : {std::pair{"naim-gpu-runtime", kGpuRuntimeProfile},
                                      std::pair{"naim-container-runtime", kContainerRuntimeProfile},
                                      std::pair{"naim-skill-runner", kSkillRunnerProfile}}) {
    const auto profile = root / "etc/apparmor.d" / name;
    Write(profile, content, kFileMode);
    if (load && process_runner_.RunCommand({parser.string(), "-r", profile.string()}) != 0) {
      throw std::runtime_error("AppArmor did not load the profile " + profile.string());
    }
  }
}

std::filesystem::path NodeSecurityFiles::AppArmorParser(const std::filesystem::path& root) {
  for (const auto* folder : {"usr/sbin", "sbin"}) {
    const auto parser = root / folder / "apparmor_parser";
    if (std::filesystem::exists(parser)) {
      return parser;
    }
  }
  throw std::runtime_error("AppArmor is on, but this computer has no apparmor_parser");
}

void NodeSecurityFiles::MakeFolder(const std::filesystem::path& folder) {
  if (std::filesystem::exists(folder)) {
    return;
  }
  MakeFolder(folder.parent_path());
  std::filesystem::create_directory(folder);
  std::filesystem::permissions(folder, kProgramMode);
}

void NodeSecurityFiles::Write(const std::filesystem::path& path, const std::string& content,
                              const std::filesystem::perms mode) {
  MakeFolder(path.parent_path());
  // AppArmor and the agent do not read a name with a first dot.
  const auto pending = path.parent_path() / ("." + path.filename().string() + ".new");
  std::filesystem::remove(pending);
  std::ofstream output(pending, std::ios::binary);
  output << content;
  output.close();
  if (!output) {
    throw std::runtime_error("failed to write file '" + pending.string() + "'");
  }
  std::filesystem::permissions(pending, mode);
  std::filesystem::rename(pending, path);
}

}  // namespace naim::launcher
