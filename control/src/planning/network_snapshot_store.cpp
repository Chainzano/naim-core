#include "naim/control/planning/network_snapshot_store.h"

namespace naim::controller {

ControllerNetworkSnapshotStore::ControllerNetworkSnapshotStore(
    naim::ControllerStore& store)
    : store_(store) {}

bool ControllerNetworkSnapshotStore::Save(
    const naim::NetworkSnapshot& snapshot) {
  // An unstamped or unowned view is not a capture; reject it instead of
  // persisting a row that could never be the "latest" of anything.
  if (snapshot.controller_name.empty() || snapshot.captured_at_ms <= 0) {
    return false;
  }
  store_.SaveNetworkSnapshot(snapshot);
  return true;
}

std::optional<naim::NetworkSnapshot>
ControllerNetworkSnapshotStore::LoadLatest() const {
  return store_.LoadLatestNetworkSnapshot();
}

}  // namespace naim::controller