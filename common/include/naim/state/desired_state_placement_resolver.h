#pragma once

#include <optional>
#include <string>

#include "naim/state/models.h"

namespace naim {

class DesiredStatePlacementResolver final {
 public:
  explicit DesiredStatePlacementResolver(const DesiredState& state);

  bool HasExecutionNode() const;
  std::optional<std::string> ExecutionNodeName() const;
  std::string DefaultNodeName() const;

 private:
  std::optional<std::string> ResolvePlacementTargetAlias() const;

  const DesiredState& state_;
};

}  // namespace naim
