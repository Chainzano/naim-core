#pragma once

#include <cstdint>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/runtime/office/office_model.h"

namespace naim::office {

// Interprets the free text of an `office.agents` entry into the profile of the
// agent: name, character, manner of speech, emoji, interests and look. The
// profile changes only the manner of the agent texts and its look in the
// clients of the plane. It gives no tools and changes no rules.
//
// Profile fields: name, summary, personality, speech_style, emoji_style,
// interests (strings), appearance {description, hair_color, eye_color,
// skin_tone, outfit_color, accent_color (#RRGGBB), hair_length (short, medium
// or long), accessories (strings)}.
class OfficeAgentProfiler final {
 public:
  static constexpr int kMaxAttempts = 5;
  static constexpr std::int64_t kRetryMs = 30000;
  static constexpr std::size_t kMaxTextChars = 2000;

  explicit OfficeAgentProfiler(OfficeModel& model);

  // `role` is empty for a universal agent. Throws std::runtime_error when the
  // answer is not a profile.
  nlohmann::json Interpret(const std::string& role, const std::string& text, int slot) const;

  // The structured output of the interpretation turn.
  static nlohmann::json ResponseFormat();
  // Clips the texts and lists and replaces a color that is not #RRGGBB with a
  // color of the slot. Throws std::runtime_error when the name is empty.
  static nlohmann::json Normalize(const nlohmann::json& answer, int slot);
  // The prompt part of an agent of the office state: its profile, the raw
  // text while the profile is not ready, or an empty text.
  static std::string Persona(const nlohmann::json& agent);
  // The name of an agent of the office state, or an empty text.
  static std::string Name(const nlohmann::json& agent);

 private:
  OfficeModel& model_;
};

}  // namespace naim::office
