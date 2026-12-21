#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/campus/campus_revision_log.h"
#include "naim/control/campus/campus_snapshot_builder.h"

namespace naim::controller {

// The campus read model of GET /api/v1/campus: site totals, districts,
// plants (node pools) and planes. A client that sends the `epoch` and the
// `revision` of its last answer gets only the changed and removed entries.
class CampusService final {
 public:
  static constexpr const char* kContract = "naim-campus/1";

  CampusService();

  // Leader-election integration: when set, the campus payload carries the
  // elected network leader (`network_leader`, null when nobody is elected)
  // so Fabri clients can see which controller owns delegation routing.
  void SetNetworkLeaderProvider(
      std::function<std::optional<std::string>()> provider) {
    network_leader_provider_ = std::move(provider);
  }

  nlohmann::json BuildPayload(const std::string& db_path, int stale_after_seconds,
                              const std::optional<std::int64_t>& since,
                              const std::optional<std::string>& epoch);

 private:
  static std::string NewEpoch();

  std::string epoch_;
  CampusSnapshotBuilder snapshot_builder_;
  std::function<std::optional<std::string>()> network_leader_provider_;
  // Serializes the build and the log update, so that revisions follow the
  // order of the snapshots.
  std::mutex mutex_;
  CampusRevisionLog revision_log_;
};

}  // namespace naim::controller
