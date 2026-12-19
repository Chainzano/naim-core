#pragma once

#include <chrono>
#include <optional>
#include <stop_token>
#include <thread>

namespace naim {

// Asks for a stop when the program gets SIGTERM or Ctrl+C. Only a program makes
// this object, and not more than one can live. With a limit, work that does not
// end in this time is cut: the program ends with the exit code 0.
class StopSignal final {
 public:
  explicit StopSignal(std::optional<std::chrono::milliseconds> limit = std::nullopt);
  ~StopSignal();
  StopSignal(const StopSignal&) = delete;
  StopSignal& operator=(const StopSignal&) = delete;

  std::stop_token Token() const { return stop_.get_token(); }

 private:
  void Watch(std::stop_token end);

  std::optional<std::chrono::milliseconds> limit_;
  std::stop_source stop_;
  std::jthread watch_;
};

}  // namespace naim
