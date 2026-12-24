#pragma once

#include <optional>

#include <sqlite3.h>

#include "naim/planning/network_snapshot.h"

namespace naim {

// Append-only persistence of network snapshots in the controller's
// SQLite store: one row per capture (id, captured_at_ms, controller_name,
// payload_json), latest-first reads.
class NetworkSnapshotRepository final {
 public:
  explicit NetworkSnapshotRepository(sqlite3* db);

  // Inserts a new capture; never updates or deletes existing rows.
  void SaveNetworkSnapshot(const NetworkSnapshot& snapshot);

  // Keeps only the newest capture: atomically replaces any stored rows with
  // `snapshot` (no history retained).
  void SaveLatestNetworkSnapshot(const NetworkSnapshot& snapshot);

  // The latest capture (max captured_at_ms, ties broken by insertion
  // order), or nullopt when none has been stored or the stored payload
  // no longer parses.
  std::optional<NetworkSnapshot> LoadLatestNetworkSnapshot() const;

 private:
  sqlite3* db_;
};

}  // namespace naim