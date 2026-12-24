#include "naim/runtime/knowledge/knowledge_text_processor.h"

#include <algorithm>
#include <cctype>
#include <set>
#include <sstream>

#include <rocksdb/write_batch.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

#include "naim/text/unicode_casefold.h"

namespace naim::knowledge_runtime {

bool KnowledgeTextProcessor::JsonArrayContainsString(
    const nlohmann::json& values,
    const std::string& expected) {
  if (!values.is_array()) {
    return false;
  }
  for (const auto& value : values) {
    if (value.is_string() && value.get<std::string>() == expected) {
      return true;
    }
  }
  return false;
}

std::string KnowledgeTextProcessor::Lowercase(std::string value) {
  return naim::CaseFoldUtf8(value);
}

std::string KnowledgeTextProcessor::TermText(const std::string& value) {
  auto folded = naim::CaseFoldUtf8(value);
  // Preserve UTF-8 byte offsets while replacing punctuation with separators.
  const auto* bytes = reinterpret_cast<const uint8_t*>(folded.data());
  const auto length = static_cast<int32_t>(folded.size());
  for (int32_t i = 0; i < length;) {
    const auto start = i;
    UChar32 ch;
    U8_NEXT(bytes, i, length, ch);
    if (!u_isalnum(ch) && !(U_GET_GC_MASK(ch) & U_GC_M_MASK)) {
      std::fill(folded.begin() + start, folded.begin() + i, ' ');
    }
  }
  return folded;
}

bool KnowledgeTextProcessor::ShouldIndexTerms(const nlohmann::json& block) {
  return block.value("text_index_mode", std::string("full")) == "full";
}

void KnowledgeTextProcessor::IndexTerms(
    rocksdb::WriteBatchBase& batch,
    const nlohmann::json& block) {
  if (!ShouldIndexTerms(block)) {
    return;
  }
  IndexTerms(batch, block, TermsForBlock(block));
}

void KnowledgeTextProcessor::IndexTerms(
    rocksdb::WriteBatchBase& batch,
    const nlohmann::json& block,
    const std::vector<std::string>& terms) {
  const std::string block_id = block.value("block_id", std::string{});
  if (block_id.empty()) {
    return;
  }
  const auto reference = nlohmann::json{{"block_id", block_id}}.dump();
  for (const auto& term : terms) {
    batch.Put("terms:" + term + ":" + block_id, reference);
  }
}

std::vector<std::string> KnowledgeTextProcessor::TermsForBlock(
    const nlohmann::json& block) {
  constexpr std::size_t kMaximumTermsPerBlock = 1024;
  constexpr std::size_t kMaximumTermBytes = 128;
  std::set<std::string> terms;
  auto add_terms = [&](const std::string& text) {
    if (terms.size() >= kMaximumTermsPerBlock) {
      return;
    }
    std::string current;
    bool term_too_long = false;
    const auto flush = [&]() {
      if (!current.empty() && !term_too_long) {
        terms.insert(current);
      }
      current.clear();
      term_too_long = false;
    };
    for (char ch : TermText(text)) {
      if (ch != ' ') {
        if (current.size() < kMaximumTermBytes) {
          current.push_back(ch);
        } else {
          term_too_long = true;
        }
      } else {
        flush();
        if (terms.size() >= kMaximumTermsPerBlock) {
          return;
        }
      }
    }
    flush();
  };

  add_terms(block.value("title", std::string{}));
  add_terms(block.value("body", std::string{}));
  return std::vector<std::string>(terms.begin(), terms.end());
}

std::vector<nlohmann::json> KnowledgeTextProcessor::ChunkSource(
    const std::string& source_key,
    const std::string& block_id,
    const std::string& content) {
  std::vector<nlohmann::json> chunks;
  std::string current;
  int index = 0;
  auto flush = [&]() {
    if (current.empty()) {
      return;
    }
    chunks.push_back(nlohmann::json{
        {"chunk_id", source_key.substr(0, 16) + ".chunk." + std::to_string(index++)},
        {"source_key", source_key},
        {"block_id", block_id},
        {"text", current},
        {"token_estimate", std::max<std::size_t>(1, current.size() / 4)},
    });
    current.clear();
  };

  std::istringstream input(content);
  std::string line;
  while (std::getline(input, line)) {
    if (line.empty()) {
      flush();
      continue;
    }
    if (current.size() + line.size() > 1200) {
      flush();
    }
    if (!current.empty()) {
      current += "\n";
    }
    current += line;
  }
  flush();

  if (chunks.empty() && !content.empty()) {
    chunks.push_back(nlohmann::json{
        {"chunk_id", source_key.substr(0, 16) + ".chunk.0"},
        {"source_key", source_key},
        {"block_id", block_id},
        {"text", content},
        {"token_estimate", std::max<std::size_t>(1, content.size() / 4)},
    });
  }
  return chunks;
}

std::vector<nlohmann::json> KnowledgeTextProcessor::ExtractClaims(
    const std::string& source_key,
    const std::string& block_id,
    const std::vector<nlohmann::json>& chunks) {
  std::vector<nlohmann::json> claims;
  int index = 0;
  for (const auto& chunk : chunks) {
    std::istringstream input(chunk.value("text", std::string{}));
    std::string sentence;
    while (std::getline(input, sentence, '.')) {
      sentence.erase(
          sentence.begin(),
          std::find_if(sentence.begin(), sentence.end(), [](unsigned char ch) {
            return std::isspace(ch) == 0;
          }));
      if (sentence.size() < 16) {
        continue;
      }
      claims.push_back(nlohmann::json{
          {"claim_id", source_key.substr(0, 16) + ".claim." + std::to_string(index++)},
          {"source_key", source_key},
          {"block_id", block_id},
          {"text", sentence},
          {"confidence", 0.65},
      });
    }
  }
  return claims;
}

}  // namespace naim::knowledge_runtime
