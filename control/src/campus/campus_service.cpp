#include "naim/control/campus/campus_service.h"

#include <random>
#include <string_view>

namespace naim::controller {

using nlohmann::json;

CampusService::CampusService() : epoch_(NewEpoch()) {}

std::string CampusService::NewEpoch() {
  static constexpr std::string_view kHex = "0123456789abcdef";
  std::random_device device;
  std::string epoch;
  for (int index = 0; index < 16; ++index) {
    epoch.push_back(kHex[device() % kHex.size()]);
  }
  return epoch;
}

json CampusService::BuildPayload(const std::string& db_path, int stale_after_seconds,
                                 const std::optional<std::int64_t>& since,
                                 const std::optional<std::string>& epoch) {
  std::lock_guard lock(mutex_);
  const auto snapshot = snapshot_builder_.Build(db_path, stale_after_seconds);
  const auto changes = revision_log_.Update(
      snapshot.entries, epoch.has_value() && *epoch == epoch_ ? since : std::nullopt);

  json payload{{"contract", kContract},
               {"epoch", epoch_},
               {"revision", changes.revision},
               {"full", changes.full},
               {"totals", snapshot.totals},
               {"network_leader", nullptr},
               {"districts", json::array()},
               {"plants", json::array()},
               {"planes", json::array()},
               {"removed",
                {{"districts", json::array()}, {"plants", json::array()}, {"planes", json::array()}}}};
  for (const auto index : changes.changed) {
    const auto& entry = snapshot.entries.at(index);
    payload[entry.kind + "s"].push_back(entry.value);
  }
  for (const auto& [kind, name] : changes.removed) {
    payload["removed"][kind + "s"].push_back(name);
  }
  if (network_leader_provider_) {
    if (const auto leader = network_leader_provider_())
      payload["network_leader"] = *leader;
  }
  return payload;
}

}  // namespace naim::controller
