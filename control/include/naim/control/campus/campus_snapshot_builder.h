#pragma once

#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/campus/campus_plane_status_policy.h"
#include "naim/control/campus/campus_snapshot.h"
#include "naim/control/infra/controller_runtime_support_service.h"
#include "naim/runtime/runtime_status.h"
#include "naim/state/models.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// Builds the campus of the controller from the stored state: districts of
// planes, plants (node pools) with their GPU servers, and one short entry for
// each plane with its status, placement and office counts. The office counts
// come from the office runtime status that hostd reports.
class CampusSnapshotBuilder final {
 public:
  // The district of a plane without a district.
  static constexpr const char* kOtherDistrict = "Other";

  CampusSnapshot Build(const std::string& db_path, int stale_after_seconds) const;

 private:
  using NodeMap = std::map<std::string, CampusNodeView>;
  // Reported instance statuses by plane name and instance name.
  using StatusMap =
      std::map<std::pair<std::string, std::string>, naim::RuntimeProcessStatus>;

  // The registered, observed and planned nodes, and the instance statuses that
  // online nodes report.
  NodeMap CollectNodes(naim::ControllerStore& store,
                       const std::vector<naim::DesiredState>& desired_states,
                       int stale_after_seconds, StatusMap* statuses) const;
  void AddGpuTelemetry(const naim::HostObservation& observation, CampusNodeView* node) const;
  CampusEntry BuildPlaneEntry(const naim::PlaneRecord& plane, const naim::DesiredState* desired,
                              const NodeMap& nodes, const StatusMap& statuses,
                              CampusPlaneSummary* summary) const;
  static CampusEntry BuildDistrictEntry(const std::string& name, const CampusGroupView& view);
  static CampusEntry BuildPlantEntry(const std::string& pool,
                                     const std::vector<std::string>& members,
                                     const NodeMap& nodes, const CampusGroupView* view);
  static void AddOffice(CampusOfficeCounts* counts, const naim::OfficeRuntimeSummary& office);
  static void WriteOffice(const CampusOfficeCounts& counts, nlohmann::json* value);
  static void AddInbox(const std::string& plane, const std::string& district,
                       const naim::OfficeRuntimeSummary& office, CampusSnapshot* snapshot);
  static nlohmann::json OfficeJson(const naim::OfficeRuntimeSummary& office);
  static std::vector<std::string> Sorted(const std::set<std::string>& values);

  ControllerRuntimeSupportService runtime_support_service_;
  CampusPlaneStatusPolicy status_policy_;
};

}  // namespace naim::controller
