#pragma once

#include <optional>
#include <cstddef>
#include <string>
#include <string_view>

namespace naim::infer {

// Observes a copy of the HTTP reply. It never changes bytes sent to the client.
class ModelResponseObservation {
 public:
  void Read(std::string_view bytes, double elapsed_ms);
  void EndOfInput();
  void SetStatus(int status) { status_ = status; complete_ = true; }
  void MarkHandoff() { handed_off_ = true; }
  bool HandedOff() const { return handed_off_; }
  bool Completed() const { return complete_ && (!event_stream_ || terminal_boundary_); }
  // Wire offset of the terminal data line delimiter, once seen.
  std::optional<std::size_t> HoldBoundary() const {
    return terminal_boundary_ ? terminal_boundary_ : pending_boundary_;
  }
  int Status() const { return status_; }
  bool Succeeded() const {
    return status_ >= 200 && status_ < 300 && Completed();
  }
  std::optional<double> FirstTextMs() const { return first_text_ms_; }

 private:
  void ReadBody(std::string_view bytes, std::size_t offset, double elapsed_ms);
  void ReadEvents(std::string_view bytes, std::size_t offset, double elapsed_ms);

  std::string wire_;
  std::string line_;
  std::optional<std::string> event_;
  std::optional<std::size_t> terminal_boundary_;
  std::optional<std::size_t> pending_boundary_;
  std::size_t received_ = 0;
  std::size_t chunk_remaining_ = 0;
  enum class ChunkPart { Size, Data, End, Trailers };
  ChunkPart chunk_part_ = ChunkPart::Size;
  std::optional<double> first_text_ms_;
  int status_ = 0;
  std::optional<std::size_t> body_remaining_;
  bool complete_ = false;
  bool handed_off_ = false;
  bool event_stream_ = false;
  bool chunked_ = false;
  bool skip_line_feed_ = false;
  bool stopped_ = false;
};

}  // namespace naim::infer
