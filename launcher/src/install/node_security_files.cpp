#include "naim/install/install/node_security_files.h"

#include <fstream>
#include <stdexcept>
#include <utility>

#include "naim/install/install/install_options_error.h"
#include "naim/install/platform/process_runner.h"
#include "node_security_files_content.h"

namespace naim::launcher {

namespace {

using std::filesystem::perms;

constexpr perms kFileMode = perms::owner_read | perms::owner_write | perms::group_read |
                            perms::others_read;
constexpr perms kProgramMode =
    kFileMode | perms::owner_exec | perms::group_exec | perms::others_exec;

}  // namespace

NodeSecurityFiles::NodeSecurityFiles()
    : NodeSecurityFiles([](const std::vector<std::string>& command) {
        return ProcessRunner().RunCommand(command);
      }) {}

NodeSecurityFiles::NodeSecurityFiles(RunProgram run_program)
    : run_program_(std::move(run_program)) {}

NodeSecurityState NodeSecurityFiles::Install(const std::filesystem::path& host_root,
                                             const bool load_profiles) const {
  if (!host_root.is_absolute() || !std::filesystem::is_directory(host_root)) {
    throw InstallOptionsError("The root folder of the computer must be an absolute path: " +
                              host_root.string());
  }
  const bool app_armor = AppArmorIsOn(host_root);
  const bool load = app_armor && load_profiles;
  // It throws before a file changes.
  const auto parser = load ? AppArmorParser(host_root) : std::string();

  const auto programs = host_root / "usr/lib/naim/security";
  Write(programs / "runtime-network.py", kRuntimeNetworkProgram, kProgramMode);
  Write(programs / "skill-runner-cgroup.py", kSkillRunnerCgroupProgram, kProgramMode);
  Write(host_root / "etc/naim/security/naim-skill-runner.seccomp.json", kSkillRunnerSeccomp,
        kFileMode);
  for (const auto& [name, content] : {std::pair{"naim-gpu-runtime", kGpuRuntimeProfile},
                                      std::pair{"naim-container-runtime", kContainerRuntimeProfile},
                                      std::pair{"naim-skill-runner", kSkillRunnerProfile}}) {
    const auto profile = std::string("/etc/apparmor.d/") + name;
    Write(host_root / profile.substr(1), content, kFileMode);
    // A profile includes files of the computer, so the parser runs in the root folder.
    if (load &&
        run_program_({"/usr/sbin/chroot", host_root.string(), parser, "-r", profile}) != 0) {
      throw std::runtime_error("AppArmor did not load the profile " + profile);
    }
  }
  if (!app_armor) {
    return NodeSecurityState::kAppArmorOff;
  }
  return load ? NodeSecurityState::kLoaded : NodeSecurityState::kNotLoaded;
}

bool NodeSecurityFiles::AppArmorIsOn(const std::filesystem::path& host_root) {
  // The folder of the module is there also when AppArmor is off.
  std::ifstream enabled(host_root / "sys/module/apparmor/parameters/enabled");
  return enabled.get() == 'Y';
}

std::string NodeSecurityFiles::AppArmorParser(const std::filesystem::path& host_root) {
  for (const std::string parser : {"/usr/sbin/apparmor_parser", "/sbin/apparmor_parser"}) {
    if (std::filesystem::exists(host_root / parser.substr(1))) {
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
