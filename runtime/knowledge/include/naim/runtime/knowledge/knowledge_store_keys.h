#pragma once

#include <string>
#include <string_view>

#include "naim/knowledge/knowledge_types.h"

namespace naim::knowledge_runtime {

class KnowledgeStoreKeys final {
 public:
  static constexpr std::string_view kDefaultShardId = "kv_default";

  static std::string EventKey(naim::knowledge::KnowledgeSequence sequence);
  static std::string SentinelWatcherSequenceKey(const std::string& watcher_id);
};

}  // namespace naim::knowledge_runtime
