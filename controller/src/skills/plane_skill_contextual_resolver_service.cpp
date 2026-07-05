#include "skills/plane_skill_contextual_resolver_service.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "http/controller_http_transport.h"
#include "skills/plane_skills_target_resolver.h"

namespace naim::controller {

namespace {

struct ContextualSkillCandidate {
  std::string id;
  std::string name;
  std::string description;
  std::string content;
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
  static const std::unordered_set<std::string> kIgnoredTokens = {
      "about",      "after",      "agent",      "apply",     "available",
      "before",     "build",      "check",      "catalog",   "change",
      "code",       "context",    "controller", "cypher",    "debug",
      "default",
      "enabled",    "explain",    "field",      "from",      "have",
      "the",        "and",        "for",        "are",       "this",
      "interaction","into",       "local",      "mode",      "must",
      "demoexchange",
      "plane",      "please",     "request",    "response",  "runtime",
      "service",    "should",     "skill",      "skills",    "source",
      "that",       "their",                     "through",   "when",
      "with",       "without",    "пожалуйста", "нужно",     "просто",
      "обычной",    "человеческой","речи",      "сделай",    "сделать",
      "надо",       "через",      "перед",      "тем",       "как",
      "объясни",    "cookie",     "что",        "это",       "эта",
      "этот",       "эти",        "мой",        "мои",       "моя",
      "мою",        "твой",       "твои",       "твоя",      "по",
      "на",         "из",         "под",        "над",       "от",
      "для",        "или",        "ли",         "уже",       "где",
      "когда",      "какой",      "какая",      "какие",     "какое",
      "как",        "мне",        "меня",       "нам",       "нас",
      "тебе",       "тебя",       "его",        "ее",        "её",
      "их",         "так",        "же",         "вот",       "там",
      "тут",        "про",        "без",        "кто",       "ты",
  };

  static const std::unordered_map<std::string, std::string> kCanonicalAliases = {
      {"repo", "repository"},
      {"repositories", "repository"},
      {"репо", "repository"},
      {"репозиторий", "repository"},
      {"репозитория", "repository"},
      {"репозитории", "repository"},
      {"карта", "map"},
      {"карту", "map"},
      {"картой", "map"},
      {"auth", "session"},
      {"authorization", "session"},
      {"authorize", "session"},
      {"login", "session"},
      {"logout", "session"},
      {"acces", "session"},
      {"cookie", "session"},
      {"session", "session"},
      {"sessions", "session"},
      {"авторизация", "session"},
      {"авторизоваться", "session"},
      {"авторизуйся", "session"},
      {"логин", "session"},
      {"логина", "session"},
      {"выйди", "session"},
      {"выйти", "session"},
      {"сессия", "session"},
      {"сессии", "session"},
      {"сессию", "session"},
      {"куки", "session"},
      {"причина", "cause"},
      {"корень", "cause"},
      {"регрессия", "regression"},
      {"регрессии", "regression"},
      {"отладить", "debug"},
      {"отладка", "debug"},
      {"разобрать", "debug"},
      {"безопасный", "safe"},
      {"безопасно", "safe"},
      {"минимальный", "minimal"},
      {"минимально", "minimal"},
      {"патч", "patch"},
      {"исправление", "fix"},
      {"тест", "test"},
      {"тесты", "test"},
      {"деплой", "deploy"},
      {"выкатка", "deploy"},
      {"релиз", "deploy"},
      {"контракт", "contract"},
      {"эндпоинт", "endpoint"},
      {"интерфейс", "ui"},
      {"бандл", "bundle"},
      {"сборка", "build"},
      {"схема", "schema"},
      {"balanc", "balance"},
      {"balance", "balance"},
      {"balances", "balance"},
      {"баланс", "balance"},
      {"балансы", "balance"},
      {"баланса", "balance"},
      {"балансов", "balance"},
      {"остаток", "balance"},
      {"остатки", "balance"},
      {"доступные", "available"},
      {"доступный", "available"},
      {"доступно", "available"},
      {"публичный", "public"},
      {"публичные", "public"},
      {"публичная", "public"},
      {"публичное", "public"},
      {"стакан", "orderbook"},
      {"график", "chart"},
      {"графики", "chart"},
      {"пары", "pairs"},
      {"пара", "pairs"},
      {"котировки", "market"},
      {"маркет", "market"},
      {"рынок", "market"},
      {"рыночные", "market"},
      {"данные", "market"},
      {"аккаунта", "account"},
      {"аккаунт", "account"},
      {"ордера", "order"},
      {"ордер", "order"},
      {"ордерами", "order"},
      {"ордеров", "order"},
      {"лимитный", "limit"},
      {"лимитная", "limit"},
      {"лимитныйй", "limit"},
      {"рыночный", "market"},
      {"покупка", "buy"},
      {"купить", "buy"},
      {"покупку", "buy"},
      {"продажа", "sell"},
      {"продать", "sell"},
      {"подтверждение", "confirm"},
      {"подтвердить", "confirm"},
      {"подтверди", "confirm"},
      {"confirmation", "confirm"},
      {"подписаться", "subscribe"},
      {"подписать", "subscribe"},
      {"подпиши", "subscribe"},
      {"подписки", "subscribe"},
      {"подписка", "subscribe"},
      {"сравни", "compare"},
      {"сравнить", "compare"},
      {"сравнение", "compare"},
      {"найди", "discover"},
      {"найти", "discover"},
      {"подбери", "discover"},
      {"лучших", "discover"},
      {"сильных", "discover"},
      {"subscribing", "subscribe"},
      {"subscribe", "subscribe"},
      {"following", "follow"},
      {"unfollowing", "unfollow"},
      {"трейдер", "trader"},
      {"трейдера", "trader"},
      {"трейдеров", "trader"},
      {"копитрейдинг", "copytrading"},
      {"копи", "copytrading"},
      {"копи-трейдинг", "copytrading"},
      {"копитрейдинга", "copytrading"},
      {"просадка", "drawdown"},
      {"просадке", "drawdown"},
      {"комнаты", "room"},
      {"комната", "room"},
      {"канал", "stream"},
      {"каналы", "stream"},
      {"каналов", "stream"},
      {"пользовательские", "user"},
      {"пользовательских", "user"},
      {"приватные", "protected"},
      {"приватных", "protected"},
      {"защищенные", "protected"},
      {"защищённых", "protected"},
      {"поток", "stream"},
      {"потоки", "stream"},
      {"streams", "stream"},
      {"socket", "socketio"},
      {"socketio", "socketio"},
      {"валидатор", "validator"},
      {"валидаторы", "validator"},
      {"проектор", "projector"},
      {"проекторы", "projector"},
      {"рендерер", "renderer"},
      {"рендереры", "renderer"},
      {"хранилище", "store"},
      {"жизненный", "lifecycle"},
      {"цикл", "lifecycle"},
      {"закрытие", "closeout"},
      {"тикет", "issue"},
      {"рефакторинг", "refactor"},
      {"правила", "rules"},
      {"скилл", "skill"},
      {"скиллы", "skill"},
      {"навык", "skill"},
      {"навыки", "skill"},
      {"триггер", "trigger"},
      {"триггеры", "trigger"},
      {"авторинг", "authoring"},
  };

  auto canonicalize = [&](std::string token) {
    if (token.size() > 5 && token.ends_with("ies")) {
      token = token.substr(0, token.size() - 3) + "y";
    } else if (token.size() > 5 && token.ends_with("es")) {
      token = token.substr(0, token.size() - 2);
    } else if (token.size() > 4 && token.ends_with('s')) {
      token.pop_back();
    }

    const auto alias = kCanonicalAliases.find(token);
    if (alias != kCanonicalAliases.end()) {
      return alias->second;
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
    if ((!important_short_token && token.size() < 3) ||
        kIgnoredTokens.count(token) > 0) {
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

bool IsAssistantIdentityPrompt(const std::string& prompt) {
  const std::string normalized = NormalizeSkillText(prompt);
  static const std::array<std::string_view, 8> kIdentityPhrases = {
      "кто ты",
      "кто вы",
      "что ты",
      "что вы",
      "who are you",
      "what are you",
      "tell me about yourself",
      "представься",
  };
  return std::any_of(
      kIdentityPhrases.begin(),
      kIdentityPhrases.end(),
      [&normalized](std::string_view phrase) {
        return normalized.find(phrase) != std::string::npos;
      });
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
    const bool internal =
        item.contains("internal") && item.at("internal").is_boolean() &&
        item.at("internal").get<bool>();
    if (internal && !include_internal) {
      continue;
    }
    candidates.push_back(ContextualSkillCandidate{
        item.value("id", std::string{}),
        item.value("name", std::string{}),
        item.value("description", std::string{}),
        item.value("content", std::string{}),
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

  HttpResponse response;
  try {
    response = PlaneSkillsTargetResolver::SendPlaneLocalRequest(
        db_path,
        desired_state.plane_name,
        *target,
        "GET",
        "/v1/skills",
        "",
        PlaneSkillsTargetResolver::DefaultJsonHeaders());
  } catch (const std::exception&) {
    return {};
  }
  if (response.status_code != 200 || response.body.empty()) {
    return {};
  }

  const auto payload = nlohmann::json::parse(response.body, nullptr, false);
  if (payload.is_discarded() || !payload.is_object() ||
      !payload.contains("skills") || !payload.at("skills").is_array()) {
    return {};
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
    std::string* rationale) {
  const std::string prompt_normalized = NormalizeSkillText(prompt_text);
  const auto prompt_terms = TokenizeRelevantTerms(prompt_text);
  const auto match_term_tokens = TokenizeTermList(candidate.match_terms);
  const auto id_terms = TokenizeRelevantTerms(candidate.id);
  const auto name_terms = TokenizeRelevantTerms(candidate.name);
  const auto description_terms = TokenizeRelevantTerms(candidate.description);
  const auto content_terms = TokenizeRelevantTerms(candidate.content);

  int score = 0;
  std::vector<std::string> matched_match_terms;
  std::vector<std::string> matched_match_phrases;
  std::vector<std::string> matched_id_terms;
  std::vector<std::string> matched_name_terms;
  std::vector<std::string> matched_description_terms;
  std::vector<std::string> matched_content_terms;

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
    if (std::find(description_terms.begin(), description_terms.end(), term) !=
        description_terms.end()) {
      matched_description_terms.push_back(term);
      score += 3;
      continue;
    }
    if (std::find(content_terms.begin(), content_terms.end(), term) !=
        content_terms.end()) {
      matched_content_terms.push_back(term);
      score += 1;
    }
  }
  if (!matched_match_terms.empty() || !matched_match_phrases.empty()) {
    score += 4;
  }

  if (matched_match_terms.empty() && matched_match_phrases.empty()) {
    score = 0;
  }

  if (matched_description_terms.size() > 4) {
    score -= static_cast<int>(matched_description_terms.size() - 4);
  }
  if (matched_content_terms.size() > 4) {
    score -= static_cast<int>(matched_content_terms.size() - 4);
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
    if (!matched_description_terms.empty()) {
      parts.push_back(
          "description terms: " + JoinTerms(matched_description_terms));
    }
    if (!matched_content_terms.empty()) {
      parts.push_back("content terms: " + JoinTerms(matched_content_terms));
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
  if (IsAssistantIdentityPrompt(prompt_text)) {
    return selection;
  }

  std::vector<std::pair<int, nlohmann::json>> scored;
  for (const auto& candidate : candidates) {
    std::string rationale;
    const int score = ScoreCandidate(prompt_text, candidate, &rationale);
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
  for (std::size_t index = 0;
       index < scored.size() && index < kMaximumSelectedSkills;
       ++index) {
    if (index > 0) {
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
