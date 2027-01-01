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
  void SetStatus(int status) { status_ = status; complete_ = true; }
  void MarkHandoff() { handed_off_ = true; }
  bool HandedOff() const { return handed_off_; }
  bool Completed() const { return event_stream_ ? stream_done_ : complete_; }
  int Status() const { return status_; }
  bool Succeeded() const {
    return status_ >= 200 && status_ < 300 && (!event_stream_ || stream_done_);
  }
  std::optional<double> FirstTextMs() const { return first_text_ms_; }

 private:
  void ReadEvents(std::string_view bytes, double elapsed_ms);

  std::string wire_;
  std::string event_;
  std::optional<double> first_text_ms_;
  int status_ = 0;
  std::optional<std::size_t> body_remaining_;
  bool complete_ = false;
  bool handed_off_ = false;
  bool event_stream_ = false;
  bool chunked_ = false;
  bool stream_done_ = false;
  bool stopped_ = false;
};

}  // namespace naim::infer
