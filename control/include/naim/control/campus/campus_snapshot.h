#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/runtime/runtime_status.h"

namespace naim::controller {

// One object of the campus: a district, a plant (node pool) or a plane.
// `name` is unique in its kind.
struct CampusEntry {
  std::string kind;
  std::string name;
  nlohmann::json value;
};

// All campus objects at one time and the totals of the site.
struct CampusSnapshot {
  nlohmann::json totals = nlohmann::json::object();
  std::vector<CampusEntry> entries;
  // The pending approvals and open questions that the offices report, with
  // the plane and the district of each item.
  nlohmann::json inbox = nlohmann::json::array();
  // The planes that need the operator: their counts and the number of their
  // items in `inbox`. An office reports only its oldest items.
  nlohmann::json inbox_planes = nlohmann::json::array();
};

// The answer of the revision log for one request.
struct CampusChanges {
  std::int64_t revision = 0;
  // True: the client gets all entries and replaces its copy.
  bool full = true;
  // Indexes of the snapshot entries that the client gets.
  std::vector<std::size_t> changed;
  // Kind and name of the entries that the client removes.
  std::vector<std::pair<std::string, std::string>> removed;
};

// The facts that set the status of one plane.
struct CampusPlaneFacts {
  std::string state;
  int generation = 0;
  int applied_generation = 0;
  std::vector<std::string> offline_nodes;
  std::vector<std::string> failed_apply_nodes;
  std::vector<std::string> failed_instances;
  std::vector<std::string> starting_instances;
  std::vector<std::string> hot_nodes;
};

struct CampusPlaneStatus {
  std::string status;
  std::vector<std::string> reasons;
};

// One node as the campus shows it.
struct CampusNodeView {
  std::string pool;
  std::string health = "unknown";
  std::string availability = "active";
  bool offline = true;
  bool hot = false;
  bool apply_failed = false;
  std::string observed_plane;
  nlohmann::json gpus = nlohmann::json::array();
  int gpu_count = 0;
  int utilization_sum = 0;
  std::optional<int> max_temperature_c;
};

// Office counts of a plane, a district or the site.
struct CampusOfficeCounts {
  int agents = 0;
  int working = 0;
  int waiting = 0;
  int idle = 0;
  int pending_approvals = 0;
  int open_questions = 0;
};

// What a district or a plant collects from its planes. `names` are the
// plants of a district or the districts of a plant.
struct CampusGroupView {
  int planes = 0;
  std::map<std::string, int> statuses;
  CampusOfficeCounts office;
  std::set<std::string> names;
};

// What the totals and the groups need from one plane entry.
struct CampusPlaneSummary {
  std::string district;
  std::string status;
  std::set<std::string> plants;
  std::optional<naim::OfficeRuntimeSummary> office;
};

}  // namespace naim::controller
