#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "naim/control/campus/campus_snapshot.h"

namespace naim::controller {

// Gives a revision to each change of a campus entry, so that a client can
// ask only for the changes after its revision. The log is in memory: after a
// controller restart all clients get a full answer. The log is not thread
// safe; its owner serializes the calls.
class CampusRevisionLog final {
 public:
  // At most this many removed entries stay in the log. When the log forgets
  // them, an older revision gets a full answer.
  static constexpr std::size_t kMaxRemovedEntries = 10000;

  // Records the entries of a new snapshot and selects the entries for a
  // client with revision `since` (none: a full answer).
  CampusChanges Update(const std::vector<CampusEntry>& entries,
                       const std::optional<std::int64_t>& since);

 private:
  struct Known {
    std::string text;
    std::int64_t revision = 0;
  };

  static std::string Key(const std::string& kind, const std::string& name);

  std::int64_t revision_ = 0;
  // The oldest revision that can get a delta answer.
  std::int64_t floor_ = 1;
  std::map<std::string, Known> known_;
  std::map<std::string, std::int64_t> removed_;
};

}  // namespace naim::controller
