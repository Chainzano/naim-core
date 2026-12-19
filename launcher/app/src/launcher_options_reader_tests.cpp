#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "naim/launcher/launcher_install_options_reader.h"
#include "naim/launcher/launcher_run_options_reader.h"

namespace {

using naim::launcher::GeneratedConfigLoader;
using naim::launcher::InstallLayoutResolver;
using naim::launcher::LauncherCommandLine;
using naim::launcher::LauncherInstallOptionsReader;
using naim::launcher::LauncherRunOptionsReader;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("launcher_options_reader_tests: " + message);
  }
}

// A variable of the environment for one test.
class Variable final {
 public:
  Variable(const char* name, const std::string& value) : name_(name) {
    setenv(name, value.c_str(), 1);
  }
  ~Variable() { unsetenv(name_); }

 private:
  const char* name_;
};

void TestControllerInstallation() {
  const InstallLayoutResolver layouts;
  const LauncherInstallOptionsReader reader(layouts);
  const auto simple = reader.Controller("/bin/naim-node", LauncherCommandLine({}));
  Expect(simple.target.binary_path == "/bin/naim-node" && !simple.target.skip_systemctl &&
             simple.target.layout.config_path == layouts.DefaultInstallLayout().config_path &&
             simple.node_name == "local-hostd" && simple.control.listen_port == 18080 &&
             !simple.agent && !simple.connector,
         "wrong defaults");

  const auto all = reader.Controller(
      "/bin/naim-node",
      LauncherCommandLine({"--with-hostd", "--with-connector", "--node", "n1", "--listen-port",
                           "81", "--connector-port", "82", "--compose-mode", "skip",
                           "--storage-root", "/disks", "--state-root", "/state",
                           "--mcp-allowed-hosts", "a, b", "--skip-systemctl"}));
  Expect(all.target.skip_systemctl && all.target.layout.state_root == "/state" &&
             all.node_name == "n1" && all.control.listen_port == 81 &&
             all.control.mcp_allowed_hosts == "a, b",
         "the options of the server are not read");
  Expect(all.agent && all.agent->compose_mode == "skip" && all.agent->storage_root == "/disks" &&
             !all.agent->managed_disk_trim_interval_sec,
         "the options of the agent are not read");
  Expect(all.connector && all.connector->listen_port == 82,
         "the options of the connector are not read");
}

void TestHostdInstallation() {
  const InstallLayoutResolver layouts;
  const auto options = LauncherInstallOptionsReader(layouts).Hostd(
      "/bin/naim-node",
      LauncherCommandLine({"--controller", "http://c:1", "--onboarding-key-file", "/key",
                           "--transport", "in", "--listen", "0.0.0.0:5",
                           "--managed-disk-trim-interval-sec", "0"}));
  Expect(options.connection.controller_url == "http://c:1" &&
             options.connection.onboarding_key_file == "/key" &&
             options.connection.transport_mode == "in" &&
             options.connection.listen_address == "0.0.0.0:5" &&
             options.agent.managed_disk_trim_interval_sec == 0,
         "the options of the agent are not read");
}

void TestRun() {
  const auto folder =
      std::filesystem::temp_directory_path() / ("naim-launcher-" + std::to_string(getpid()));
  std::filesystem::create_directories(folder);
  const auto file = folder / "config.toml";
  std::ofstream(file) << "[controller]\nlisten_port = 81\nlocal_hostd_enabled = true\n"
                         "[hostd]\nnode_name = \"n1\"\ncontroller_url = \"http://c:1\"\n";
  const InstallLayoutResolver layouts;
  const GeneratedConfigLoader configs(layouts);
  const LauncherRunOptionsReader reader(layouts, configs);
  {
    const Variable config("NAIM_CONFIG", file.string());
    const Variable service("NAIM_SERVICE_MODE", "1");
    const auto server = reader.Controller(LauncherCommandLine({"--db", "/db"}));
    Expect(server.db_path == "/db" && server.listen_port == 81 && server.with_hostd &&
               server.node_name == "n1" && server.mode.service && !server.mode.foreground,
           "the server does not use its configuration");
    Expect(reader.Controller(LauncherCommandLine({"--listen-port", "82", "--without-hostd"}))
                   .listen_port == 82,
           "a flag has no priority");
    const auto agent = reader.Hostd(LauncherCommandLine({"--foreground"}));
    Expect(agent.controller_url == "http://c:1" && agent.node_name == "n1" &&
               agent.mode.foreground && agent.storage_root == "/var/lib/naim",
           "the agent does not use its configuration");
    const auto node = folder / "node.json";
    std::ofstream(node) << R"({"paths": {"storage_root": "/disks"}})";
    const Variable node_config("NAIM_NODE_CONFIG_PATH", node.string());
    Expect(reader.Hostd(LauncherCommandLine({})).storage_root == "/disks",
           "the agent does not use the folder of the node configuration");
  }
  std::filesystem::remove_all(folder);
}

}  // namespace

int launcher_options_reader_tests() {
  TestControllerInstallation();
  TestHostdInstallation();
  TestRun();
  return 0;
}
