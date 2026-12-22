#include "naim/control/planning/network_leader_state.h"

#include <iostream>

namespace naim::controller {

NetworkLeaderState::NetworkLeaderState(std::string controller_name)
    : controller_name_(std::move(controller_name)) {}

void NetworkLeaderState::Load(naim::ControllerStore& store) {
  std::lock_guard<std::mutex> lock(mu_);
  leader_ = store.LoadControllerSetting(kNetworkLeaderSettingKey);
}

naim::LeaderElectionResult NetworkLeaderState::Reconcile(
    naim::ControllerStore& store, const naim::NetworkSnapshot& snapshot) {
  const naim::LeaderElectionResult result =
      naim::ElectNetworkLeader(snapshot.AsNodeStates());
  const std::optional<std::string> elected = result.leader;
  std::lock_guard<std::mutex> lock(mu_);
  if (elected != leader_) {
    if (elected.has_value()) {
      store.UpsertControllerSetting(kNetworkLeaderSettingKey, *elected);
    } else if (leader_.has_value()) {
      // No controller is eligible: clear the persisted leader as well, so a
      // restart cannot resurrect the stale name (Load reads it back).
      store.DeleteControllerSetting(kNetworkLeaderSettingKey);
    }
    std::cout << "network leader: "
              << (leader_.has_value() ? *leader_ : std::string("<none>"))
              << " -> "
              << (elected.has_value() ? *elected : std::string("<none>"))
              << "\n";
    leader_ = elected;
  }
  return result;
}

std::optional<std::string> NetworkLeaderState::CurrentLeader() const {
  std::lock_guard<std::mutex> lock(mu_);
  return leader_;
}

bool NetworkLeaderState::IsLocalLeader() const {
  std::lock_guard<std::mutex> lock(mu_);
  return leader_.has_value() && *leader_ == controller_name_;
}

}  // namespace naim::controller