#include "naim/runtime/knowledge/knowledge_store_keys.h"

#include <iomanip>
#include <sstream>

#include "naim/security/crypto_utils.h"

namespace naim::knowledge_runtime {

std::string KnowledgeStoreKeys::KnowledgeId(const std::string& knowledge_id,
                                            const std::string& block_id) {
  return knowledge_id.empty() ? "knowledge." + block_id : knowledge_id;
}

std::string KnowledgeStoreKeys::EventKey(naim::knowledge::KnowledgeSequence sequence) {
  std::ostringstream stream;
  stream << "events:" << std::setw(20) << std::setfill('0') << sequence;
  return stream.str();
}

std::string KnowledgeStoreKeys::SentinelWatcherSequenceKey(const std::string& watcher_id) {
  return "meta:sentinel_watcher_sequence:" + naim::ComputeSha256Hex(watcher_id);
}

}  // namespace naim::knowledge_runtime
