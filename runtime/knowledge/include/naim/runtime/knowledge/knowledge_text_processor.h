#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace rocksdb {
class WriteBatchBase;
}

namespace naim::knowledge_runtime {

class KnowledgeTextProcessor final {
 public:
  static bool JsonArrayContainsString(
      const nlohmann::json& values,
      const std::string& expected);
  static std::string TermText(const std::string& value);
  static std::string Lowercase(std::string value);
  static bool ShouldIndexTerms(const nlohmann::json& block);
  static std::vector<std::string> TermsForBlock(const nlohmann::json& block);
  static void IndexTerms(rocksdb::WriteBatchBase& batch, const nlohmann::json& block);
  static void IndexTerms(
      rocksdb::WriteBatchBase& batch,
      const nlohmann::json& block,
      const std::vector<std::string>& terms);
  static std::vector<nlohmann::json> ChunkSource(
      const std::string& source_key,
      const std::string& block_id,
      const std::string& content);
  static std::vector<nlohmann::json> ExtractClaims(
      const std::string& source_key,
      const std::string& block_id,
      const std::vector<nlohmann::json>& chunks);
};

}  // namespace naim::knowledge_runtime
