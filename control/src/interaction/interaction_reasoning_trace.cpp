#include "naim/control/interaction/interaction_reasoning_trace.h"

namespace naim::controller {

bool InteractionReasoningTrace::Requested(const DesiredState& state,
                                          const nlohmann::json& payload) {
  return state.interaction.has_value() && state.interaction->reasoning_trace &&
         payload.is_object() &&
         payload.value("include_reasoning", nlohmann::json{}) == true;
}

std::string InteractionReasoningTrace::Text(const nlohmann::json& object) {
  if (!object.is_object()) {
    return {};
  }
  // A vLLM release can send both names with the same text. Use the first.
  for (const auto* key : {"reasoning_content", "reasoning"}) {
    if (object.contains(key) && object.at(key).is_string() &&
        !object.at(key).get_ref<const std::string&>().empty()) {
      return object.at(key).get<std::string>();
    }
  }
  return {};
}

std::string InteractionReasoningTrace::Take(nlohmann::json* object) {
  if (object == nullptr || !object->is_object()) {
    return {};
  }
  auto text = Text(*object);
  object->erase("reasoning_content");
  object->erase("reasoning");
  return text;
}

void InteractionReasoningTrace::Append(const std::string& text) {
  if (truncated_ || text.empty()) {
    return;
  }
  if (text_.size() + text.size() <= kMaxBytes) {
    text_ += text;
    return;
  }
  // Cut before a UTF-8 continuation byte so the text stays valid.
  std::size_t cut = kMaxBytes - text_.size();
  while (cut > 0 &&
         (static_cast<unsigned char>(text[cut]) & 0xC0U) == 0x80U) {
    --cut;
  }
  text_.append(text, 0, cut);
  truncated_ = true;
}

void InteractionReasoningTrace::Append(const InteractionReasoningTrace& other) {
  Append(other.text_);
  truncated_ = truncated_ || other.truncated_;
}

void InteractionReasoningTrace::AttachTo(nlohmann::json* message) const {
  if (message == nullptr || !message->is_object() || empty()) {
    return;
  }
  (*message)["reasoning_content"] = text_;
  if (truncated_) {
    (*message)["reasoning_content_truncated"] = true;
  }
}

}  // namespace naim::controller
