#include "naim/control/campus/campus_revision_log.h"

#include <set>
#include <utility>

namespace naim::controller {

std::string CampusRevisionLog::Key(const std::string& kind, const std::string& name) {
  return kind + "/" + name;
}

CampusChanges CampusRevisionLog::Update(const std::vector<CampusEntry>& entries,
                                        const std::optional<std::int64_t>& since) {
  std::vector<std::string> keys;
  std::vector<std::string> texts;
  keys.reserve(entries.size());
  texts.reserve(entries.size());
  std::set<std::string> present;
  bool changed = false;
  for (const auto& entry : entries) {
    keys.push_back(Key(entry.kind, entry.name));
    texts.push_back(entry.value.dump());
    present.insert(keys.back());
    const auto found = known_.find(keys.back());
    changed = changed || found == known_.end() || found->second.text != texts.back();
  }
  for (const auto& known : known_) {
    changed = changed || !present.contains(known.first);
  }
  if (changed) {
    ++revision_;
    for (std::size_t index = 0; index < entries.size(); ++index) {
      auto& known = known_[keys[index]];
      if (known.revision == 0 || known.text != texts[index]) {
        known.text = std::move(texts[index]);
        known.revision = revision_;
      }
      removed_.erase(keys[index]);
    }
    for (auto it = known_.begin(); it != known_.end();) {
      if (present.contains(it->first)) {
        ++it;
        continue;
      }
      removed_[it->first] = revision_;
      it = known_.erase(it);
    }
    if (removed_.size() > kMaxRemovedEntries) {
      removed_.clear();
      floor_ = revision_;
    }
  }

  CampusChanges changes;
  changes.revision = revision_;
  changes.full = !since.has_value() || *since < floor_ || *since > revision_;
  for (std::size_t index = 0; index < entries.size(); ++index) {
    if (changes.full || known_.at(keys[index]).revision > *since) {
      changes.changed.push_back(index);
    }
  }
  if (!changes.full) {
    for (const auto& [key, revision] : removed_) {
      if (revision > *since) {
        const auto slash = key.find('/');
        changes.removed.emplace_back(key.substr(0, slash), key.substr(slash + 1));
      }
    }
  }
  return changes;
}

}  // namespace naim::controller
