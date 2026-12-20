#include "naim/install/install/node_security_files.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>

#include "naim/core/platform_compat.h"
#include "naim/install/install/launcher_install_service.h"

namespace {

namespace fs = std::filesystem;
using naim::launcher::InstallLayout;
using naim::launcher::NodeSecurityFiles;
using naim::launcher::ProcessRunner;

void Expect(const bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("node_security_files_tests: " + message);
  }
}

std::string Read(const fs::path& path) {
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input), {}};
}

// The root folder of a computer for one test.
class Computer final {
 public:
  explicit Computer(const std::string& name)
      : root_(fs::temp_directory_path() /
              ("naim-node-security-" + name + "-" +
               std::to_string(naim::platform::CurrentProcessId()))) {
    fs::create_directories(root_);
  }
  ~Computer() { fs::remove_all(root_); }

  const fs::path& root() const { return root_; }
  InstallLayout layout() const {
    return {root_ / "etc/naim-node/config.toml", root_ / "state", root_ / "log",
            root_ / "etc/systemd/system"};
  }
  // The kernel has AppArmor. The parser writes its arguments to a file.
  void AddAppArmor(const int exit_code) const {
    fs::create_directories(root_ / "sys/module/apparmor");
    fs::create_directories(root_ / "usr/sbin");
    const auto parser = root_ / "usr/sbin/apparmor_parser";
    std::ofstream(parser) << "#!/bin/sh\necho \"$@\" >> '" << (root_ / "loaded").string()
                          << "'\nexit " << exit_code << "\n";
    fs::permissions(parser, fs::perms::owner_all);
  }

 private:
  fs::path root_;
};

void TestFiles() {
  const Computer computer("files");
  const ProcessRunner programs;
  // The second installation replaces a file with a wrong content and mode.
  const auto network = computer.root() / "usr/lib/naim/security/runtime-network.py";
  NodeSecurityFiles(programs).Install(computer.layout(), true);
  std::ofstream(network) << "old";
  fs::permissions(network, fs::perms::all);
  NodeSecurityFiles(programs).Install(computer.layout(), true);

  const fs::path scripts = fs::path(NAIM_SOURCE_DIR) / "scripts";
  const auto program_mode = static_cast<fs::perms>(0755);
  const auto file_mode = static_cast<fs::perms>(0644);
  struct File {
    std::string path;
    std::string source;
    fs::perms mode;
  };
  for (const auto& [path, source, mode] :
       {File{"usr/lib/naim/security/runtime-network.py", "naim-runtime-network.py", program_mode},
        File{"usr/lib/naim/security/skill-runner-cgroup.py", "naim-skill-runner-cgroup.py",
             program_mode},
        File{"etc/naim/security/naim-skill-runner.seccomp.json",
             "security/naim-skill-runner.seccomp.json", file_mode},
        File{"etc/apparmor.d/naim-gpu-runtime", "security/naim-gpu-runtime.apparmor", file_mode},
        File{"etc/apparmor.d/naim-container-runtime", "security/naim-container-runtime.apparmor",
             file_mode},
        File{"etc/apparmor.d/naim-skill-runner", "security/naim-skill-runner.apparmor",
             file_mode}}) {
    const auto installed = computer.root() / path;
    Expect(Read(installed) == Read(scripts / source) && !Read(installed).empty(),
           path + " is not its source");
    Expect(fs::status(installed).permissions() == mode, path + " has a wrong mode");
    Expect(fs::status(installed.parent_path()).permissions() == program_mode,
           "the folder of " + path + " has a wrong mode");
  }
}

void TestAppArmor() {
  const ProcessRunner programs;
  const NodeSecurityFiles files(programs);
  const Computer loads("loads");
  loads.AddAppArmor(0);
  files.Install(loads.layout(), false);
  Expect(!fs::exists(loads.root() / "loaded"), "the profiles are loaded without a request");
  files.Install(loads.layout(), true);
  std::string expected;
  for (const auto* name : {"naim-gpu-runtime", "naim-container-runtime", "naim-skill-runner"}) {
    expected += "-r " + (loads.root() / "etc/apparmor.d" / name).string() + "\n";
  }
  Expect(Read(loads.root() / "loaded") == expected, "the profiles are not loaded");

  const auto refuses = [&files](const Computer& computer) {
    try {
      files.Install(computer.layout(), true);
    } catch (const std::runtime_error&) {
      return true;
    }
    return false;
  };
  const Computer fails("fails");
  fails.AddAppArmor(1);
  Expect(refuses(fails), "a profile that is not loaded must be an error");
  const Computer no_parser("no-parser");
  fs::create_directories(no_parser.root() / "sys/module/apparmor");
  Expect(refuses(no_parser) && !fs::exists(no_parser.root() / "usr"),
         "AppArmor without its parser must change no file");
}

// Only an installation with the agent on a system layout gets the files.
void TestInstallation() {
  const naim::launcher::InstallLayoutResolver layouts;
  const ProcessRunner programs;
  const naim::launcher::LauncherInstallService service(layouts, programs);
  const auto installs = [&](const std::string& name, const bool agent, const fs::path& systemd) {
    const Computer computer(name);
    naim::launcher::ControllerInstallOptions options;
    options.target = {.layout = computer.layout(), .binary_path = "/bin/true",
                      .skip_systemctl = true};
    options.target.layout.systemd_dir = computer.root() / systemd;
    options.control.internal_listen_host = "127.0.0.1";
    if (agent) {
      options.agent.emplace();
    }
    service.InstallController(options);
    return fs::exists(computer.root() / "usr/lib/naim/security/runtime-network.py");
  };
  Expect(installs("agent", true, "etc/systemd/system"), "the agent has no files");
  Expect(!installs("control", false, "etc/systemd/system"), "a control node needs no files");
  Expect(!installs("user", true, ".config/systemd/user"), "a user service cannot have the files");

  const Computer remote("remote");
  naim::launcher::HostdInstallOptions options;
  options.target = {.layout = remote.layout(), .binary_path = "/bin/true", .skip_systemctl = true};
  options.connection.controller_url = "http://127.0.0.1:18080";
  service.InstallHostd(options);
  Expect(fs::exists(remote.root() / "etc/naim/security/naim-skill-runner.seccomp.json"),
         "an agent of another control node has no files");
  Expect(Read(remote.root() / "etc/systemd/system/naim-node-hostd.service")
                 .find("\nEnvironment=NAIM_HOSTD_CONTROLLER_URL=http://127.0.0.1:18080\n") !=
             std::string::npos,
         "the service of the agent does not have the URL of its control node");
}

}  // namespace

int node_security_files_tests() {
  TestFiles();
  TestAppArmor();
  TestInstallation();
  std::cout << "node security files tests passed\n";
  return 0;
}
