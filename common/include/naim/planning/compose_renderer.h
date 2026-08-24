#pragma once

#include <map>
#include <string>

#include "naim/state/models.h"

namespace naim {

struct ContainerLoggingConfig {
  std::string driver;
  std::string max_size;
  std::string max_file;
  std::string compress;
};

ContainerLoggingConfig ResolveContainerLoggingConfig();
ContainerLoggingConfig ResolveContainerLoggingConfig(
  const std::map<std::string, std::string>& overrides);
std::string RenderContainerLoggingYaml(
  const ContainerLoggingConfig& config,
  const std::string& indent);
std::string RenderComposeYaml(const NodeComposePlan& plan);

}  // namespace naim
