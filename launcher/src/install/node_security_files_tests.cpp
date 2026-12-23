#include "naim/install/install/node_security_files.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "internal_listen_host.h"
#include "naim/core/platform_compat.h"
#include "naim/install/install/install_result_text.h"
#include "naim/install/install/launcher_install_service.h"
#include "naim/security/control_node_key.h"

namespace {

namespace fs = std::filesystem;
using naim::launcher::InstallLayout;
using naim::launcher::NodeSecurityFiles;
using naim::launcher::NodeSecurityState;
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
            root_ / "units", root_};
  }
  // `enabled` is the answer of the kernel: the folder of the module is there also when
  // AppArmor is off.
  void AddAppArmor(const std::string& enabled, const bool parser = true) const {
    fs::create_directories(root_ / "sys/module/apparmor/parameters");
    std::ofstream(root_ / "sys/module/apparmor/parameters/enabled") << enabled << "\n";
    if (parser) {
      fs::create_directories(root_ / "usr/sbin");
      std::ofstream(root_ / "usr/sbin/apparmor_parser") << "parser";
    }
  }

 private:
  fs::path root_;
};

void TestFiles() {
  const Computer computer("files");
  computer.AddAppArmor("N");
  const NodeSecurityFiles files;
  // The second installation replaces a file with a wrong content and mode.
  const auto network = computer.root() / "usr/lib/naim/security/runtime-network.py";
  files.Install(computer.root(), true);
  std::ofstream(network) << "old";
  fs::permissions(network, fs::perms::all);
  files.Install(computer.root(), true);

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
  std::vector<std::vector<std::string>> commands;
  int exit_code = 0;
  const NodeSecurityFiles files([&](const std::vector<std::string>& command) {
    commands.push_back(command);
    return exit_code;
  });
  const Computer off("off");
  off.AddAppArmor("N", /*parser=*/false);
  Expect(files.Install(off.root(), true) == NodeSecurityState::kAppArmorOff && commands.empty(),
         "a computer with AppArmor off needs no parser");

  const Computer on("on");
  on.AddAppArmor("Y");
  Expect(files.Install(on.root(), false) == NodeSecurityState::kNotLoaded && commands.empty(),
         "the profiles are loaded without a request");
  Expect(files.Install(on.root(), true) == NodeSecurityState::kLoaded, "no profile is loaded");
  std::vector<std::vector<std::string>> expected;
  for (const std::string name : {"naim-gpu-runtime", "naim-container-runtime",
                                 "naim-skill-runner"}) {
    expected.push_back({"/usr/sbin/chroot", on.root().string(), "/usr/sbin/apparmor_parser", "-r",
                        "/etc/apparmor.d/" + name});
  }
  Expect(commands == expected, "the parser of the computer does not load the profiles");

  const auto refuses = [&files](const fs::path& root) {
    try {
      files.Install(root, true);
    } catch (const std::runtime_error&) {
      return true;
    }
    return false;
  };
  exit_code = 1;
  Expect(refuses(on.root()), "a profile that is not loaded must be an error");
  const Computer no_parser("no-parser");
  no_parser.AddAppArmor("Y", /*parser=*/false);
  Expect(refuses(no_parser.root()) && !fs::exists(no_parser.root() / "usr"),
         "AppArmor without its parser must change no file");
  const Computer no_sys("no-sys");
  Expect(refuses(no_sys.root()) && fs::is_empty(no_sys.root()),
         "an unknown state of AppArmor must change no file");
  Expect(files.Install(no_sys.root(), false) == NodeSecurityState::kNotLoaded,
         "an unknown state of AppArmor must not be \"off\"");
  Expect(refuses(no_parser.root() / "missing") && refuses("relative"),
         "a wrong root folder must be an error");
}

// In a container an absolute link of the computer leads to a folder of the container.
void TestLinks() {
  const NodeSecurityFiles files;
  const Computer container("container");
  const Computer computer("links");
  computer.AddAppArmor("N", /*parser=*/false);
  fs::create_directories(computer.root() / "real/lib");
  fs::create_directory_symlink("real", computer.root() / "usr");
  fs::create_directory_symlink(container.root(), computer.root() / "etc");
  bool refused = false;
  try {
    files.Install(computer.root(), true);
  } catch (const std::runtime_error& error) {
    refused = std::string(error.what()).contains("is a link to");
  }
  Expect(refused && fs::is_empty(container.root()), "a link out of the root folder is accepted");
  Expect(fs::exists(computer.root() / "real/lib/naim/security/runtime-network.py"),
         "a link in the root folder is refused");
}

// Only an installation with the agent gets the files, and its text tells what is missing.
void TestInstallation() {
  const naim::launcher::InstallLayoutResolver layouts;
  const ProcessRunner programs;
  const naim::launcher::LauncherInstallService service(layouts, programs);
  const auto install = [&](const Computer& computer, const bool agent, const bool user) {
    naim::launcher::ControllerInstallOptions options;
    options.target = {.layout = computer.layout(), .binary_path = "/bin/true",
                      .skip_systemctl = true};
    if (user) {
      options.target.layout.host_root.reset();
    }
    options.control.internal_listen_host = "127.0.0.1";
    if (agent) {
      options.agent.emplace();
    }
    return service.InstallController(options);
  };
  const auto has_files = [](const Computer& computer) {
    return fs::exists(computer.root() / "usr/lib/naim/security/runtime-network.py");
  };
  const auto text = [](const naim::launcher::InstallResult& result) {
    return naim::launcher::InstallResultText::Of(result);
  };
  const std::string command = "\nnext_step_security=sudo naim-cli node security\n";

  const Computer agent("agent");
  agent.AddAppArmor("Y");
  const auto not_loaded = text(install(agent, /*agent=*/true, /*user=*/false));
  Expect(has_files(agent), "the agent has no files");
  Expect(not_loaded.contains("profiles NOT loaded") && not_loaded.contains(command),
         "the text does not tell that the profiles are not loaded: " + not_loaded);
  const Computer control("control");
  Expect(!install(control, /*agent=*/false, /*user=*/false).security && !has_files(control),
         "a control node needs no files");
  const Computer user("user");
  const auto no_files = text(install(user, /*agent=*/true, /*user=*/true));
  Expect(!has_files(user), "a user service cannot have the files");
  Expect(no_files.contains("NOT installed") && no_files.contains(command),
         "the text does not tell that the files are missing: " + no_files);

  const Computer remote("remote");
  remote.AddAppArmor("N");
  naim::launcher::HostdInstallOptions options;
  options.target = {.layout = remote.layout(), .binary_path = "/bin/true", .skip_systemctl = true};
  options.connection.controller_url = "http://127.0.0.1:18080";
  options.connection.onboarding_key = "temporary-onboarding-fixture";
  const auto result = service.InstallHostd(options);
  const auto onboarding_key = remote.layout().state_root / "secrets" / "hostd-onboarding.key";
  Expect(fs::is_regular_file(onboarding_key) &&
             fs::status(onboarding_key).permissions() ==
                 (fs::perms::owner_read | fs::perms::owner_write),
         "hostd installation must store its onboarding key with mode 0600");
  Expect(has_files(remote) && result.security == NodeSecurityState::kAppArmorOff &&
             !text(result).contains(command),
         "an agent of another control node has no files");
  Expect(Read(remote.root() / "units/naim-node-hostd.service")
                 .find("\nEnvironment=NAIM_HOSTD_CONTROLLER_URL=http://127.0.0.1:18080\n") !=
             std::string::npos,
         "the service of the agent does not have the URL of its control node");
}

void TestPrivateKeyInstallationModes() {
  const naim::launcher::InstallLayoutResolver layouts;
  const ProcessRunner programs;
  const naim::launcher::LauncherInstallService service(layouts, programs);
  constexpr auto private_mode = fs::perms::owner_read | fs::perms::owner_write;

  for (const bool controller : {true, false}) {
    const std::string node = controller ? "controller" : "hostd";
    const auto install = [&](const Computer& computer) {
      const naim::launcher::InstallTarget target{
          .layout = computer.layout(), .binary_path = "/bin/true", .skip_systemctl = true};
      if (controller) {
        naim::launcher::ControllerInstallOptions options;
        options.target = target;
        options.control.internal_listen_host = "127.0.0.1";
        (void)service.InstallController(options);
      } else {
        naim::launcher::HostdInstallOptions options;
        options.target = target;
        options.connection.controller_url = "http://127.0.0.1:18080";
        (void)service.InstallHostd(options);
      }
    };
    const auto key_paths = [&](const Computer& computer) {
      const auto state_root = computer.layout().state_root;
      const auto keys_root = state_root / "keys";
      return std::pair{
          keys_root / (node + ".key.b64"),
          controller ? naim::ControlNodeKey::PublicKeyFile(state_root)
                     : keys_root / "hostd.pub.b64"};
    };

    const Computer installed(node + "-key-mode");
    fs::permissions(installed.root(), fs::perms::owner_all);
    installed.AddAppArmor("N");
    install(installed);
    const auto [private_key, public_key] = key_paths(installed);
    Expect(fs::is_regular_file(private_key) && fs::is_regular_file(public_key) &&
               fs::status(private_key).permissions() == private_mode,
           node + " installation must create a private key with mode 0600");

    const auto private_before = Read(private_key);
    const auto public_before = Read(public_key);
    Expect(!private_before.empty() && !public_before.empty(),
           node + " installation must create a complete key pair");
    fs::permissions(private_key, private_mode | fs::perms::group_read | fs::perms::others_read);
    install(installed);
    Expect(fs::status(private_key).permissions() == private_mode &&
               Read(private_key) == private_before && Read(public_key) == public_before,
           node + " reinstall must restore 0600 and preserve the existing pair");

    Expect(fs::remove(public_key), node + " test must remove its own public key file");
    install(installed);
    Expect(fs::status(private_key).permissions() == private_mode &&
               Read(private_key) == private_before && Read(public_key) == public_before,
           node + " reinstall must recover the missing public key from the existing private key");

    const auto refuses_install = [&](const Computer& computer) {
      try {
        install(computer);
      } catch (const std::runtime_error&) {
        return true;
      }
      return false;
    };
    Expect(fs::remove(private_key), node + " test must remove its own private key file");
    Expect(refuses_install(installed) && !fs::exists(private_key) && Read(public_key) == public_before,
           node + " reinstall must not replace the identity when the private key is missing");

    const auto target_file = installed.root() / "unrelated";
    std::ofstream(target_file) << "fixture";
    fs::permissions(target_file, fs::perms::owner_read);
    fs::create_symlink(target_file, private_key);
    Expect(refuses_install(installed) && fs::status(target_file).permissions() == fs::perms::owner_read,
           node + " reinstall must not change permissions through a link");

    const Computer blocked(node + "-blocked-public-key");
    fs::permissions(blocked.root(), fs::perms::owner_all);
    blocked.AddAppArmor("N");
    const auto [blocked_private, blocked_public] = key_paths(blocked);
    fs::create_directories(blocked_public);
    Expect(refuses_install(blocked) && fs::is_directory(blocked_public),
           node + " installation must refuse an unwritable public-key path");
    const auto private_status = fs::symlink_status(blocked_private);
    Expect(!fs::exists(private_status) ||
               (fs::is_regular_file(private_status) && private_status.permissions() == private_mode),
           node + " public-key failure must not leave an exposed private key");
  }
}

}  // namespace

int node_security_files_tests() {
  using naim::launcher::SelectInternalListenHost;
  Expect(SelectInternalListenHost("203.0.113.8 2001:db8::1") == "127.0.0.1" &&
             SelectInternalListenHost("") == "127.0.0.1",
         "a host without a private IPv4 address must use loopback");
  Expect(SelectInternalListenHost("203.0.113.8 172.32.0.1 172.31.0.1 10.1.1.1") == "172.31.0.1",
         "the first private IPv4 address must take precedence");
  TestFiles();
  TestAppArmor();
  TestLinks();
  TestInstallation();
  TestPrivateKeyInstallationModes();
  std::cout << "node security files tests passed\n";
  return 0;
}
