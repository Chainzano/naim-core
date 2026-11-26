#include "skills/plane_skill_contextual_resolver_service.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "http/controller_http_transport.h"
#include "skills/plane_skills_target_resolver.h"
#include "skills/skill_version_input.h"

namespace naim::controller {

namespace {

// An instructions skill with a current version that may run. The first line
// of the usage text has the weight of the former description.
struct ContextualSkillCandidate {
  std::string id;
  std::string name;
  std::string usage_summary;
  std::string usage;
  std::vector<std::string> match_terms;
  bool internal = false;
};

constexpr int kMinimumContextualScore = 6;
constexpr std::size_t kMaximumSelectedSkills = 3;
constexpr int kSecondaryScoreGapLimit = 3;
constexpr int kSecondaryScorePercentOfTop = 85;

std::string NormalizeSkillText(const std::string& value) {
  auto next_code_point = [](const std::string& input, std::size_t* offset) {
    if (*offset >= input.size()) {
      return static_cast<char32_t>(0);
    }

    const auto lead = static_cast<unsigned char>(input[*offset]);
    if ((lead & 0x80U) == 0) {
      ++(*offset);
      return static_cast<char32_t>(lead);
    }

    const auto fail = [offset]() {
      ++(*offset);
      return static_cast<char32_t>(' ');
    };

    if ((lead & 0xE0U) == 0xC0U) {
      if (*offset + 1 >= input.size()) {
        return fail();
      }
      const auto b1 = static_cast<unsigned char>(input[*offset + 1]);
      if ((b1 & 0xC0U) != 0x80U) {
        return fail();
      }
      *offset += 2;
      return static_cast<char32_t>(((lead & 0x1FU) << 6) | (b1 & 0x3FU));
    }

    if ((lead & 0xF0U) == 0xE0U) {
      if (*offset + 2 >= input.size()) {
        return fail();
      }
      const auto b1 = static_cast<unsigned char>(input[*offset + 1]);
      const auto b2 = static_cast<unsigned char>(input[*offset + 2]);
      if ((b1 & 0xC0U) != 0x80U || (b2 & 0xC0U) != 0x80U) {
        return fail();
      }
      *offset += 3;
      return static_cast<char32_t>(
          ((lead & 0x0FU) << 12) | ((b1 & 0x3FU) << 6) | (b2 & 0x3FU));
    }

    if ((lead & 0xF8U) == 0xF0U) {
      if (*offset + 3 >= input.size()) {
        return fail();
      }
      const auto b1 = static_cast<unsigned char>(input[*offset + 1]);
      const auto b2 = static_cast<unsigned char>(input[*offset + 2]);
      const auto b3 = static_cast<unsigned char>(input[*offset + 3]);
      if ((b1 & 0xC0U) != 0x80U || (b2 & 0xC0U) != 0x80U ||
          (b3 & 0xC0U) != 0x80U) {
        return fail();
      }
      *offset += 4;
      return static_cast<char32_t>(((lead & 0x07U) << 18) |
                                   ((b1 & 0x3FU) << 12) |
                                   ((b2 & 0x3FU) << 6) |
                                   (b3 & 0x3FU));
    }

    return fail();
  };

  auto append_utf8 = [](char32_t code_point, std::string* output) {
    if (code_point <= 0x7F) {
      output->push_back(static_cast<char>(code_point));
      return;
    }
    if (code_point <= 0x7FF) {
      output->push_back(
          static_cast<char>(0xC0U | ((code_point >> 6) & 0x1FU)));
      output->push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
      return;
    }
    output->push_back(
        static_cast<char>(0xE0U | ((code_point >> 12) & 0x0FU)));
    output->push_back(
        static_cast<char>(0x80U | ((code_point >> 6) & 0x3FU)));
    output->push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
  };

  auto lowercase_code_point = [](char32_t code_point) {
    if (code_point >= U'A' && code_point <= U'Z') {
      return static_cast<char32_t>(code_point + 32);
    }
    if (code_point >= 0x0410 && code_point <= 0x042F) {
      return static_cast<char32_t>(code_point + 0x20);
    }
    if (code_point == 0x0401) {
      return static_cast<char32_t>(0x0451);
    }
    return code_point;
  };

  auto is_token_code_point = [](char32_t code_point) {
    if (code_point >= U'0' && code_point <= U'9') {
      return true;
    }
    if (code_point >= U'a' && code_point <= U'z') {
      return true;
    }
    if (code_point >= U'A' && code_point <= U'Z') {
      return true;
    }
    if ((code_point >= 0x0410 && code_point <= 0x044F) || code_point == 0x0401 ||
        code_point == 0x0451) {
      return true;
    }
    return false;
  };

  std::string normalized;
  normalized.reserve(value.size() * 2);
  std::size_t offset = 0;
  while (offset < value.size()) {
    const char32_t raw = next_code_point(value, &offset);
    const char32_t code_point = lowercase_code_point(raw);
    if (is_token_code_point(code_point)) {
      append_utf8(code_point, &normalized);
    } else {
      normalized.push_back(' ');
    }
  }
  return normalized;
}

std::vector<std::string> TokenizeRelevantTerms(const std::string& value) {
  auto canonicalize = [](std::string token) {
    if (token.size() > 5 && token.ends_with("ies")) {
      token = token.substr(0, token.size() - 3) + "y";
    } else if (token.size() > 5 && token.ends_with("es")) {
      token = token.substr(0, token.size() - 2);
    } else if (token.size() > 4 && token.ends_with('s')) {
      token.pop_back();
    }
    return token;
  };

  std::vector<std::string> tokens;
  std::set<std::string> seen;
  std::stringstream stream(NormalizeSkillText(value));
  std::string token;
  while (stream >> token) {
    token = canonicalize(token);
    const bool important_short_token = token == "api" || token == "ui";
    if (!important_short_token && token.size() < 3) {
      continue;
    }
    if (seen.insert(token).second) {
      tokens.push_back(token);
    }
  }
  return tokens;
}

std::string JoinTerms(const std::vector<std::string>& items) {
  if (items.empty()) {
    return "";
  }
  std::string joined;
  for (std::size_t index = 0; index < items.size(); ++index) {
    if (index > 0) {
      joined += ", ";
    }
    joined += items[index];
  }
  return joined;
}

std::vector<std::string> TokenizeTermList(const std::vector<std::string>& values) {
  std::vector<std::string> tokens;
  std::set<std::string> seen;
  for (const auto& value : values) {
    for (const auto& token : TokenizeRelevantTerms(value)) {
      if (seen.insert(token).second) {
        tokens.push_back(token);
      }
    }
  }
  return tokens;
}

std::vector<std::string> ParseStringArray(const nlohmann::json& value) {
  if (!value.is_array()) {
    return {};
  }
  std::vector<std::string> result;
  std::set<std::string> seen;
  for (const auto& item : value) {
    if (!item.is_string()) {
      continue;
    }
    const auto term = item.get<std::string>();
    if (term.empty()) {
      continue;
    }
    if (seen.insert(term).second) {
      result.push_back(term);
    }
  }
  return result;
}

std::vector<ContextualSkillCandidate> LoadCandidatesFromSkillArray(
    const nlohmann::json& skills,
    bool include_internal) {
  std::vector<ContextualSkillCandidate> candidates;
  if (!skills.is_array()) {
    return candidates;
  }
  for (const auto& item : skills) {
    if (!item.is_object()) {
      continue;
    }
    if (item.contains("enabled") && item.at("enabled").is_boolean() &&
        !item.at("enabled").get<bool>()) {
      continue;
    }
    // Program skills are never selected lexically. A skill without a
    // current version or with a blocked current version is not available.
    if (!item.contains("kind") || !item.at("kind").is_string() ||
        item.at("kind").get<std::string>() != "instructions") {
      continue;
    }
    if (!item.contains("version") || !item.at("version").is_number_integer() ||
        item.at("version").get<int>() <= 0) {
      continue;
    }
    if (item.contains("blocked_reason") && item.at("blocked_reason").is_string() &&
        !item.at("blocked_reason").get<std::string>().empty()) {
      continue;
    }
    const bool internal =
        item.contains("internal") && item.at("internal").is_boolean() &&
        item.at("internal").get<bool>();
    if (internal && !include_internal) {
      continue;
    }
    const std::string usage =
        item.contains("usage") && item.at("usage").is_string()
            ? item.at("usage").get<std::string>()
            : std::string{};
    candidates.push_back(ContextualSkillCandidate{
        item.value("id", std::string{}),
        item.value("name", std::string{}),
        UsageSummary(usage),
        usage,
        ParseStringArray(item.value("match_terms", nlohmann::json::array())),
        internal,
    });
  }
  return candidates;
}

std::vector<ContextualSkillCandidate> LoadCandidatesFromSkillCatalog(
    const nlohmann::json& skills_payload,
    bool include_internal) {
  if (skills_payload.is_array()) {
    return LoadCandidatesFromSkillArray(skills_payload, include_internal);
  }
  if (!skills_payload.is_object() || !skills_payload.contains("skills")) {
    return {};
  }
  return LoadCandidatesFromSkillArray(
      skills_payload.at("skills"),
      include_internal);
}

std::vector<ContextualSkillCandidate> LoadPlaneLocalCandidatesFromRuntime(
    const std::string& db_path,
    const DesiredState& desired_state,
    bool include_internal) {
  if (!desired_state.skills.has_value() || !desired_state.skills->enabled) {
    return {};
  }

  const auto target = PlaneSkillsTargetResolver::ResolvePlaneLocalTarget(desired_state);
  if (!target.has_value()) {
    return {};
  }

  const auto response = PlaneSkillsTargetResolver::SendPlaneLocalRequest(
      db_path,
      desired_state.plane_name,
      *target,
      "GET",
      "/v1/skills",
      "",
      PlaneSkillsTargetResolver::DefaultJsonHeaders());
  if (response.status_code != 200 || response.body.empty()) {
    throw std::runtime_error(
        "skills runtime catalog request failed with HTTP " +
        std::to_string(response.status_code));
  }

  const auto payload = nlohmann::json::parse(response.body, nullptr, false);
  if (payload.is_discarded() || !payload.is_object() ||
      !payload.contains("skills") || !payload.at("skills").is_array()) {
    throw std::runtime_error("skills runtime returned a malformed catalog");
  }

  return LoadCandidatesFromSkillCatalog(payload, include_internal);
}

std::vector<ContextualSkillCandidate> LoadPlaneLocalCandidates(
    const std::string& db_path,
    const DesiredState& desired_state,
    bool include_internal) {
  return LoadPlaneLocalCandidatesFromRuntime(
      db_path, desired_state, include_internal);
}

int ScoreCandidate(
    const std::string& prompt_text,
    const ContextualSkillCandidate& candidate,
    std::string* rationale,
    int* exact_match_phrase_count) {
  const std::string prompt_normalized = NormalizeSkillText(prompt_text);
  const auto prompt_terms = TokenizeRelevantTerms(prompt_text);
  const auto match_term_tokens = TokenizeTermList(candidate.match_terms);
  const auto id_terms = TokenizeRelevantTerms(candidate.id);
  const auto name_terms = TokenizeRelevantTerms(candidate.name);
  const auto summary_terms = TokenizeRelevantTerms(candidate.usage_summary);
  const auto usage_terms = TokenizeRelevantTerms(candidate.usage);

  int score = 0;
  std::vector<std::string> matched_match_terms;
  std::vector<std::string> matched_match_phrases;
  std::vector<std::string> matched_id_terms;
  std::vector<std::string> matched_name_terms;
  std::vector<std::string> matched_summary_terms;
  std::vector<std::string> matched_usage_terms;

  const std::string full_name = NormalizeSkillText(candidate.name);
  if (!candidate.name.empty() &&
      prompt_normalized.find(full_name) != std::string::npos) {
    score += 12;
  }

  for (const auto& phrase : candidate.match_terms) {
    const auto normalized_phrase = NormalizeSkillText(phrase);
    if (normalized_phrase.size() < 3) {
      continue;
    }
    if (prompt_normalized.find(normalized_phrase) != std::string::npos) {
      matched_match_phrases.push_back(phrase);
      score += 10;
    }
  }
  if (exact_match_phrase_count != nullptr) {
    *exact_match_phrase_count = static_cast<int>(matched_match_phrases.size());
  }

  for (const auto& term : prompt_terms) {
    if (std::find(match_term_tokens.begin(), match_term_tokens.end(), term) !=
        match_term_tokens.end()) {
      matched_match_terms.push_back(term);
      score += 8;
      continue;
    }
    if (std::find(id_terms.begin(), id_terms.end(), term) != id_terms.end()) {
      matched_id_terms.push_back(term);
      score += 6;
      continue;
    }
    if (std::find(name_terms.begin(), name_terms.end(), term) != name_terms.end()) {
      matched_name_terms.push_back(term);
      score += 5;
      continue;
    }
    if (std::find(summary_terms.begin(), summary_terms.end(), term) !=
        summary_terms.end()) {
      matched_summary_terms.push_back(term);
      score += 3;
      continue;
    }
    if (std::find(usage_terms.begin(), usage_terms.end(), term) !=
        usage_terms.end()) {
      matched_usage_terms.push_back(term);
      score += 1;
    }
  }
  if (!matched_match_terms.empty() || !matched_match_phrases.empty()) {
    score += 4;
  }

  if (matched_match_terms.empty() && matched_match_phrases.empty()) {
    score = 0;
  }

  if (matched_summary_terms.size() > 4) {
    score -= static_cast<int>(matched_summary_terms.size() - 4);
  }
  if (matched_usage_terms.size() > 4) {
    score -= static_cast<int>(matched_usage_terms.size() - 4);
  }

  if (rationale != nullptr) {
    std::vector<std::string> parts;
    if (!matched_match_phrases.empty()) {
      parts.push_back("match phrases: " + JoinTerms(matched_match_phrases));
    }
    if (!matched_match_terms.empty()) {
      parts.push_back("match terms: " + JoinTerms(matched_match_terms));
    }
    if (!matched_id_terms.empty()) {
      parts.push_back("id terms: " + JoinTerms(matched_id_terms));
    }
    if (!matched_name_terms.empty()) {
      parts.push_back("name terms: " + JoinTerms(matched_name_terms));
    }
    if (!matched_summary_terms.empty()) {
      parts.push_back(
          "usage summary terms: " + JoinTerms(matched_summary_terms));
    }
    if (!matched_usage_terms.empty()) {
      parts.push_back("usage terms: " + JoinTerms(matched_usage_terms));
    }
    *rationale = JoinTerms(parts);
  }

  return score;
}

ContextualSkillSelection ResolveCandidatesForPrompt(
    const std::string& prompt_text,
    const std::vector<ContextualSkillCandidate>& candidates) {
  ContextualSkillSelection selection;
  selection.candidate_count = static_cast<int>(candidates.size());
  if (prompt_text.empty() || candidates.empty()) {
    return selection;
  }
  std::vector<std::pair<int, nlohmann::json>> scored;
  for (const auto& candidate : candidates) {
    std::string rationale;
    int exact_match_phrase_count = 0;
    const int score = ScoreCandidate(
        prompt_text,
        candidate,
        &rationale,
        &exact_match_phrase_count);
    if (score < kMinimumContextualScore) {
      continue;
    }
    scored.push_back({
        score,
        nlohmann::json{
            {"id", candidate.id},
            {"name", candidate.name},
            {"source", "contextual"},
            {"score", score},
            {"rationale", rationale},
            {"exact_match_phrase_count", exact_match_phrase_count},
        },
    });
  }

  std::sort(
      scored.begin(),
      scored.end(),
      [](const auto& left, const auto& right) {
        if (left.first != right.first) {
          return left.first > right.first;
        }
        return left.second.value("id", std::string{}) <
               right.second.value("id", std::string{});
      });

  if (scored.empty()) {
    return selection;
  }

  const int top_score = scored.front().first;
  const int top_exact_match_phrase_count =
      scored.front().second.value("exact_match_phrase_count", 0);
  for (std::size_t index = 0;
       index < scored.size() && index < kMaximumSelectedSkills;
       ++index) {
    if (index > 0) {
      if (top_exact_match_phrase_count > 0 &&
          scored[index].second.value("exact_match_phrase_count", 0) == 0) {
        continue;
      }
      const int score = scored[index].first;
      const bool close_gap = (top_score - score) <= kSecondaryScoreGapLimit;
      const bool close_percent =
          (score * 100) >= (top_score * kSecondaryScorePercentOfTop);
      if (!close_gap && !close_percent) {
        continue;
      }
    }
    selection.selected_skills.push_back(scored[index].second);
    selection.selected_skill_ids.push_back(
        scored[index].second.value("id", std::string{}));
  }
  if (!selection.selected_skill_ids.empty()) {
    selection.mode = "contextual";
  }
  return selection;
}

}  // namespace

std::string PlaneSkillContextualResolverService::ExtractPromptText(
    const nlohmann::json& payload) const {
  if (payload.contains("prompt") && !payload.at("prompt").is_null()) {
    if (!payload.at("prompt").is_string()) {
      throw std::invalid_argument("prompt must be a string when provided");
    }
    return payload.at("prompt").get<std::string>();
  }
  if (!payload.contains("messages") || !payload.at("messages").is_array()) {
    throw std::invalid_argument(
        "contextual skill resolution requires either messages or prompt");
  }

  std::string text;
  for (const auto& message : payload.at("messages")) {
    if (!message.is_object() ||
        message.value("role", std::string{}) != "user" ||
        !message.contains("content") ||
        !message.at("content").is_string()) {
      continue;
    }
    if (!text.empty()) {
      text += "\n";
    }
    text += message.at("content").get<std::string>();
  }
  return text;
}

bool ExtractIncludeInternal(const nlohmann::json& payload) {
  if (!payload.contains("include_internal")) {
    return false;
  }
  if (!payload.at("include_internal").is_boolean()) {
    throw std::invalid_argument("include_internal must be a boolean when provided");
  }
  return payload.at("include_internal").get<bool>();
}

ContextualSkillSelection PlaneSkillContextualResolverService::Resolve(
    const std::string& db_path,
    const PlaneInteractionResolution& resolution,
    const nlohmann::json& payload) const {
  (void)db_path;
  ContextualSkillSelection selection;
  if (!resolution.desired_state.skills.has_value() ||
      !resolution.desired_state.skills->enabled) {
    return selection;
  }

  const auto prompt_text = ExtractPromptText(payload);
  const bool include_internal = ExtractIncludeInternal(payload);
  const auto candidates = LoadPlaneLocalCandidates(
      db_path,
      resolution.desired_state,
      include_internal);
  return ResolveCandidatesForPrompt(prompt_text, candidates);
}

ContextualSkillSelection PlaneSkillContextualResolverService::ResolveFromSkillCatalog(
    const nlohmann::json& skills_payload,
    const nlohmann::json& payload) const {
  const auto prompt_text = ExtractPromptText(payload);
  const bool include_internal = ExtractIncludeInternal(payload);
  return ResolveCandidatesForPrompt(
      prompt_text,
      LoadCandidatesFromSkillCatalog(skills_payload, include_internal));
}

nlohmann::json PlaneSkillContextualResolverService::BuildDebugPayload(
    const std::string& db_path,
    const PlaneInteractionResolution& resolution,
    const nlohmann::json& payload) const {
  const auto selection = Resolve(db_path, resolution, payload);
  return nlohmann::json{
      {"plane_name", resolution.desired_state.plane_name},
      {"skills_enabled",
       resolution.desired_state.skills.has_value() &&
           resolution.desired_state.skills->enabled},
      {"skill_resolution_mode", selection.mode},
      {"candidate_count", selection.candidate_count},
      {"selected_skill_ids", selection.selected_skill_ids},
      {"selected_skills", selection.selected_skills},
      {"prompt_text", ExtractPromptText(payload)},
  };
}

}  // namespace naim::controller
