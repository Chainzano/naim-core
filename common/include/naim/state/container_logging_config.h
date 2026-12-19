#pragma once

#include <string>

namespace naim {

struct ContainerLoggingConfig {
  std::string driver = "local";
  std::string max_size = "20m";
  std::string max_file = "5";
  std::string compress = "true";
};

}  // namespace naim
