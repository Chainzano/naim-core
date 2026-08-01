#include "naim/state/interaction_direct_proxy_secret.h"

namespace naim {

std::optional<std::string> FindInteractionDirectProxyToken(
    const DesiredState& state) {
  for (const auto& instance : state.instances) {
    if (instance.role != InstanceRole::Interaction) {
      continue;
    }
    const auto token = instance.environment.find(
        std::string(kInteractionDirectProxyTokenEnvironment));
    if (token != instance.environment.end() && !token->second.empty()) {
      return token->second;
    }
  }
  return std::nullopt;
}

bool SetInteractionDirectProxyToken(
    DesiredState* state,
    const std::string& token) {
  if (state == nullptr || token.empty()) {
    return false;
  }
  bool updated = false;
  for (auto& instance : state->instances) {
    if (instance.role != InstanceRole::Interaction) {
      continue;
    }
    instance.environment[std::string(kInteractionDirectProxyTokenEnvironment)] =
        token;
    updated = true;
  }
  return updated;
}

void RemoveInteractionDirectProxyToken(DesiredState* state) {
  if (state == nullptr) {
    return;
  }
  for (auto& instance : state->instances) {
    instance.environment.erase(
        std::string(kInteractionDirectProxyTokenEnvironment));
  }
}

}  // namespace naim
