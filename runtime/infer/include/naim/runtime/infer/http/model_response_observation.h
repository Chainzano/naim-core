#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace naim::infer {

// Observes a copy of the HTTP reply. It never changes bytes sent to the client.
class ModelResponseObservation {
 public:
  void Read(std::string_view bytes, double elapsed_ms);
  void SetStatus(int status) { status_ = status; }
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
  bool event_stream_ = false;
  bool chunked_ = false;
  bool stream_done_ = false;
  bool stopped_ = false;
};

}  // namespace naim::infer
