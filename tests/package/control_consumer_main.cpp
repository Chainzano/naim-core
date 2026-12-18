#include <iostream>

#include "naim/control/infra/controller_time_support.h"

int main() {
  const auto timestamp =
      naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(60);
  if (timestamp.empty()) {
    std::cerr << "installed Naim::Control check failed\n";
    return 1;
  }
  std::cout << "installed Naim::Control without Naim::Api: ok\n";
  return 0;
}
