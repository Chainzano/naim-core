#include "naim/runtime/worker/worker_app.h"

#include "naim/runtime/worker/worker_config_loader.h"
#include "naim/runtime/worker/worker_engine_host.h"

#include <exception>
#include <iostream>

namespace naim::worker {

WorkerApp::WorkerApp() = default;

int WorkerApp::Run() {
  try {
    WorkerConfigLoader config_loader;
    WorkerEngineHost engine_host(config_loader.Load());
    return engine_host.Run();
  } catch (const std::exception& error) {
    std::cerr << "naim-workerd: " << error.what() << "\n";
    return 1;
  }
}

}  // namespace naim::worker
