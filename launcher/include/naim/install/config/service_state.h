#pragma once

#include <string>

namespace naim::launcher {

struct ServiceState {
  std::string unit;
  bool installed = false;
};

}  // namespace naim::launcher
