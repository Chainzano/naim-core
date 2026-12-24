#pragma once

#include <string>

namespace naim::launcher {

// Select an internal address from the space-separated host addresses.
std::string SelectInternalListenHost(const std::string& addresses);

}  // namespace naim::launcher
