#pragma once

#include <map>
#include <string>

#include "naim/state/models.h"

namespace naim {

// The log options of one container. `overrides` are the variables of its service.
ContainerLoggingConfig ResolveContainerLoggingConfig(
  const ContainerLoggingConfig& defaults,
  const std::map<std::string, std::string>& overrides);
std::string RenderContainerLoggingYaml(
  const ContainerLoggingConfig& config,
  const std::string& indent);
std::string RenderComposeYaml(const NodeComposePlan& plan);

}  // namespace naim
