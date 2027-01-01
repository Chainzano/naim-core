#include "naim/runtime/infer/http/model_response_observation.h"

#include <algorithm>
#include <charconv>
#include <cctype>

#include <nlohmann/json.hpp>

namespace naim::infer {
namespace {

constexpr std::size_t kMaxPendingBytes = 65536;

bool HasText(const nlohmann::json& object, const char* field) {
  const auto found = object.find(field);
  return found != object.end() && found->is_string() &&
         !found->get_ref<const std::string&>().empty();
}

bool HasTextDelta(const nlohmann::json& payload) {
  if (!payload.is_object()) return false;
  const auto choices = payload.find("choices");
  return choices != payload.end() && choices->is_array() &&
         std::any_of(choices->begin(), choices->end(), [](const auto& choice) {
           if (!choice.is_object()) return false;
           const auto delta = choice.find("delta");
           return HasText(choice, "text") ||
                  (delta != choice.end() && delta->is_object() && HasText(*delta, "content"));
         });
}

}  // namespace

void ModelResponseObservation::ReadEvents(std::string_view bytes, double elapsed_ms) {
  event_.append(bytes);
  std::size_t consumed = 0;
  for (auto end = event_.find('\n'); end != std::string::npos;
       end = event_.find('\n', consumed)) {
    auto line = std::string_view(event_).substr(consumed, end - consumed);
    consumed = end + 1;
    if (line.ends_with('\r')) line.remove_suffix(1);
    if (!line.starts_with("data:")) continue;
    line.remove_prefix(5);
    if (line.starts_with(' ')) line.remove_prefix(1);
    if (line == "[DONE]") {
      stream_done_ = true;
      stopped_ = true;
      break;
    }
    if (!first_text_ms_ && HasTextDelta(nlohmann::json::parse(line, nullptr, false)))
      first_text_ms_ = elapsed_ms;
  }
  event_.erase(0, consumed);
  if (event_.size() > kMaxPendingBytes) {
    event_.clear();
    stopped_ = true;
  }
}

void ModelResponseObservation::Read(std::string_view bytes, double elapsed_ms) {
  if (stopped_) return;
  if (body_remaining_) {
    complete_ = bytes.size() >= *body_remaining_;
    if (complete_) stopped_ = true;
    else *body_remaining_ -= bytes.size();
    return;
  }
  if (status_ == 0) {
    wire_.append(bytes);
    const auto end = wire_.find("\r\n\r\n");
    if (end == std::string::npos) {
      if (wire_.size() > kMaxPendingBytes) stopped_ = true;
      return;
    }
    const auto space = wire_.find(' ');
    if (space == std::string::npos || space + 4 > end ||
        std::from_chars(wire_.data() + space + 1, wire_.data() + space + 4, status_).ec !=
            std::errc{}) {
      stopped_ = true;
      return;
    }
    auto headers = wire_.substr(0, end);
    std::transform(headers.begin(), headers.end(), headers.begin(), [](unsigned char ch) {
      return static_cast<char>(std::tolower(ch));
    });
    event_stream_ = headers.find("text/event-stream") != std::string::npos;
    chunked_ = headers.find("transfer-encoding: chunked") != std::string::npos;
    wire_.erase(0, end + 4);
    if (!event_stream_ && !chunked_) {
      const auto length = headers.find("\r\ncontent-length:");
      if (length != std::string::npos) {
        const auto start = headers.find_first_not_of(" \t", length + 17);
        if (start != std::string::npos) {
          const auto count = std::string_view(headers).substr(start).substr(
              0, std::string_view(headers).substr(start).find('\r'));
          std::size_t size = 0;
          const auto parsed = std::from_chars(count.data(), count.data() + count.size(), size);
          if (parsed.ec == std::errc{} && parsed.ptr == count.data() + count.size()) {
            complete_ = wire_.size() >= size;
            if (!complete_) body_remaining_ = size - wire_.size();
          }
        }
      }
      wire_.clear();
      stopped_ = !body_remaining_;
      return;
    }
  } else {
    wire_.append(bytes);
  }
  if (!chunked_) {
    ReadEvents(wire_, elapsed_ms);
    wire_.clear();
    return;
  }
  std::size_t consumed = 0;
  while (!stopped_) {
    const auto end = wire_.find("\r\n", consumed);
    if (end == std::string::npos) break;
    auto size_text = std::string_view(wire_).substr(consumed, end - consumed);
    size_text = size_text.substr(0, size_text.find(';'));
    std::size_t size = 0;
    const auto parsed = std::from_chars(size_text.data(), size_text.data() + size_text.size(),
                                        size, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != size_text.data() + size_text.size() ||
        size > kMaxPendingBytes) {
      stopped_ = true;
      break;
    }
    const auto start = end + 2;
    if (size == 0) {
      complete_ = std::string_view(wire_).substr(start).starts_with("\r\n") ||
                  wire_.find("\r\n\r\n", start) != std::string::npos;
      stopped_ = complete_;
      break;
    }
    if (wire_.size() - start < size + 2) break;
    if (event_stream_) ReadEvents(std::string_view(wire_).substr(start, size), elapsed_ms);
    consumed = start + size + 2;
  }
  wire_.erase(0, consumed);
  if (wire_.size() > kMaxPendingBytes || stopped_) {
    wire_.clear();
    stopped_ = true;
  }
}

}  // namespace naim::infer
