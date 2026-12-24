#pragma once

#include <optional>

#include "naim/planning/network_snapshot.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// INetworkSnapshotStore backed by the controller's SQLite store
// (network_snapshots table, append-only): one capture per Save,
// LoadLatest returns the freshest stored view.
class ControllerNetworkSnapshotStore final : public naim::INetworkSnapshotStore {
 public:
  explicit ControllerNetworkSnapshotStore(naim::ControllerStore& store);

  bool Save(const naim::NetworkSnapshot& snapshot) override;
  std::optional<naim::NetworkSnapshot> LoadLatest() const override;

 private:
  naim::ControllerStore& store_;
};

}  // namespace naim::controller