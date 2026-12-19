#include "naim/host/app/hostd_app.h"

#include "naim/core/node_program.h"
#include "naim/host/app/hostd_composition_root.h"

namespace naim::hostd {

HostdApp::HostdApp(int argc, char** argv) : argc_(argc), argv_(argv) {}

int HostdApp::Run() {
  HostdCompositionRoot composition_root(naim::NodeProgram::kHostd);
  return composition_root.Run(argc_, argv_);
}

}  // namespace naim::hostd
