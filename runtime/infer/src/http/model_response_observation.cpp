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

void ModelResponseObservation::ReadEvents(std::string_view bytes, std::size_t offset,
                                          double elapsed_ms) {
  if (terminal_boundary_) return;
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    const char ch = bytes[i];
    if (skip_line_feed_) {
      skip_line_feed_ = false;
      if (ch == '\n') continue;
    }
    if (ch != '\r' && ch != '\n') {
      line_ += ch;
      if (line_.size() > kMaxPendingBytes) stopped_ = true;
      if (stopped_) return;
      continue;
    }
    skip_line_feed_ = ch == '\r';
    if (line_.empty()) {
      if (event_) {
        if (*event_ == "[DONE]") {
          terminal_boundary_ = pending_boundary_;
          return;
        }
        if (!first_text_ms_ && HasTextDelta(nlohmann::json::parse(*event_, nullptr, false)))
          first_text_ms_ = elapsed_ms;
        event_.reset();
      }
    } else if (line_ == "data" || line_.starts_with("data:")) {
      auto data = std::string_view(line_).substr(std::min(line_.size(), std::size_t{5}));
      if (data.starts_with(' ')) data.remove_prefix(1);
      if (event_) *event_ += '\n';
      else event_.emplace();
      event_->append(data);
      pending_boundary_ = *event_ == "[DONE]"
          ? std::optional<std::size_t>(offset + i) : std::nullopt;
      if (event_->size() > kMaxPendingBytes) stopped_ = true;
    }
    line_.clear();
    if (stopped_) return;
  }
}

void ModelResponseObservation::Read(std::string_view bytes, double elapsed_ms) {
  if (stopped_) return;
  const auto offset = received_;
  received_ += bytes.size();
  if (status_ != 0) {
    ReadBody(bytes, offset, elapsed_ms);
    return;
  }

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
  if (!chunked_) {
    const auto length = headers.find("\r\ncontent-length:");
    if (length != std::string::npos) {
      const auto start = headers.find_first_not_of(" \t", length + 17);
      if (start != std::string::npos) {
        auto count = std::string_view(headers).substr(start);
        count = count.substr(0, count.find('\r'));
        std::size_t size = 0;
        const auto parsed = std::from_chars(count.data(), count.data() + count.size(), size);
        if (parsed.ec == std::errc{} && parsed.ptr == count.data() + count.size())
          body_remaining_ = size;
      }
      if (!body_remaining_) stopped_ = true;
    }
  }
  const std::string head = std::move(wire_);
  wire_.clear();
  if (!stopped_) ReadBody(std::string_view(head).substr(end + 4), end + 4, elapsed_ms);
}

void ModelResponseObservation::ReadBody(std::string_view bytes, std::size_t offset,
                                         double elapsed_ms) {
  if (!chunked_) {
    const auto size = std::min(bytes.size(), body_remaining_.value_or(bytes.size()));
    if (event_stream_) ReadEvents(bytes.substr(0, size), offset, elapsed_ms);
    if (body_remaining_ && !stopped_) {
      *body_remaining_ -= size;
      complete_ = *body_remaining_ == 0;
      stopped_ = complete_;
    }
    return;
  }

  while (!bytes.empty() && !stopped_) {
    if (chunk_part_ == ChunkPart::Data) {
      const auto size = std::min(bytes.size(), chunk_remaining_);
      if (event_stream_) ReadEvents(bytes.substr(0, size), offset, elapsed_ms);
      offset += size;
      bytes.remove_prefix(size);
      chunk_remaining_ -= size;
      if (chunk_remaining_ == 0) chunk_part_ = ChunkPart::End;
      continue;
    }

    const auto newline = bytes.find('\n');
    const auto count = newline == std::string_view::npos ? bytes.size() : newline + 1;
    wire_.append(bytes.substr(0, count));
    offset += count;
    bytes.remove_prefix(count);
    if (wire_.size() > kMaxPendingBytes) {
      stopped_ = true;
      break;
    }
    if (newline == std::string_view::npos) break;
    if (!wire_.ends_with("\r\n")) {
      stopped_ = true;
      break;
    }
    auto line = std::string_view(wire_).substr(0, wire_.size() - 2);
    switch (chunk_part_) {
      case ChunkPart::Size: {
        line = line.substr(0, line.find(';'));
        const auto parsed = std::from_chars(line.data(), line.data() + line.size(),
                                            chunk_remaining_, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != line.data() + line.size())
          stopped_ = true;
        else
          chunk_part_ = chunk_remaining_ == 0 ? ChunkPart::Trailers : ChunkPart::Data;
        break;
      }
      case ChunkPart::End:
        if (!line.empty()) stopped_ = true;
        chunk_part_ = ChunkPart::Size;
        break;
      case ChunkPart::Trailers:
        if (line.empty()) complete_ = stopped_ = true;
        else if (line.find(':') == std::string_view::npos) stopped_ = true;
        break;
      case ChunkPart::Data:
        break;
    }
    wire_.clear();
  }
}

void ModelResponseObservation::EndOfInput() {
  if (!stopped_ && event_stream_ && !chunked_ && !body_remaining_) complete_ = true;
  stopped_ = true;
}

}  // namespace naim::infer
