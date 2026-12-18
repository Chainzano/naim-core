#pragma once

#include <cstddef>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/state/models.h"

namespace naim::controller {

// Diagnostic copy of the model reasoning text for one interaction request.
// The controller keeps it only when the plane sets interaction.reasoning_trace
// and the request sets include_reasoning. A stream sends it live as reasoning
// events, and the text goes to the client as
// choices[0].message.reasoning_content. It is not stored or sent to a model.
class InteractionReasoningTrace {
 public:
  static constexpr std::size_t kMaxBytes = 64 * 1024;
  // Infer keeps the non-stream reasoning text when this body field is true.
  static constexpr const char* kUpstreamPayloadKey = "__naim_include_reasoning";

  static bool Requested(const DesiredState& state,
                        const nlohmann::json& payload);

  // Returns the reasoning text of a message or a stream delta. vLLM names it
  // reasoning_content or, in newer releases, reasoning.
  static std::string Text(const nlohmann::json& object);
  // Removes both reasoning fields from a message and returns the text.
  static std::string Take(nlohmann::json* object);

  void Append(const std::string& text);
  void Append(const InteractionReasoningTrace& other);
  bool empty() const { return text_.empty() && !truncated_; }

  // Adds reasoning_content, and reasoning_content_truncated when the text
  // was cut at kMaxBytes, to a client message.
  void AttachTo(nlohmann::json* message) const;

 private:
  std::string text_;
  bool truncated_ = false;
};

}  // namespace naim::controller
