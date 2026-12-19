#pragma once

#include <string>
#include <string_view>

#include "naim/knowledge/knowledge_types.h"

namespace naim::knowledge_runtime {

class KnowledgeStoreKeys final {
 public:
  static constexpr std::string_view kDefaultShardId = "kv_default";

  static std::string EventKey(naim::knowledge::KnowledgeSequence sequence);
  // The knowledge object of a block: its own id, or the default id if it is
  // empty. The store and each check of a write use this rule.
  static std::string KnowledgeId(const std::string& knowledge_id, const std::string& block_id);
  static std::string SentinelWatcherSequenceKey(const std::string& watcher_id);
};

}  // namespace naim::knowledge_runtime
