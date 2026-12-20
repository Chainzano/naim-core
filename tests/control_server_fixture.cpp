#include <exception>
#include <filesystem>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>

#include "naim/api/server/control_node.h"
#include "naim/api/settings/control_node_settings_loader.h"
#include "naim/core/stop_signal.h"
#include "naim/settings/environment.h"
#include "naim/state/sqlite_store.h"

namespace {

// The control node of the library for the tests that need a process:
//   init-db --db <file>
//   serve --db <file> --listen-host <host> --listen-port <port>
//         [--artifacts-root <folder>]
class ControlServerFixture final {
 public:
  ControlServerFixture(int argc, char** argv) : command_(argc > 1 ? argv[1] : "") {
    for (int index = 2; index + 1 < argc; index += 2) {
      options_[argv[index]] = argv[index + 1];
    }
  }

  int Run() const {
    if (command_ == "init-db") {
      naim::ControllerStore(options_.at("--db")).Initialize();
      return 0;
    }
    if (command_ == "serve") {
      return Serve();
    }
    throw std::runtime_error("use: init-db | serve");
  }

 private:
  int Serve() const {
    const auto environment = naim::Environment::OfProcess();
    const naim::controller::ControlNodeSettingsLoader loader(environment);
    const auto artifacts = options_.find("--artifacts-root");
    naim::controller::ControlNodeOptions options;
    options.db_path = options_.at("--db");
    options.artifacts_root = artifacts == options_.end() ? "artifacts" : artifacts->second;
    options.listen_host = options_.at("--listen-host");
    options.listen_port = std::stoi(options_.at("--listen-port"));
    options.settings = loader.Load();
    options.settings.control.telemetry = loader.Telemetry();
    std::filesystem::create_directories(options.artifacts_root);
    const naim::StopSignal stop(naim::controller::ControlNode::kStopLimit);
    return naim::controller::ControlNode(std::move(options)).Serve(stop.Token());
  }

  std::string command_;
  std::map<std::string, std::string> options_;
};

}  // namespace

int main(int argc, char** argv) {
  try {
    return ControlServerFixture(argc, argv).Run();
  } catch (const std::exception& error) {
    std::cerr << "error: " << error.what() << "\n";
    return 1;
  }
}
