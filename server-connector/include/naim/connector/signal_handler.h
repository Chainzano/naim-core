#pragma once

#include <atomic>


class SignalHandler final {
 public:
  static void Install(std::atomic<bool>& stop_requested);

 private:
  static void HandleSignal(int signal_number);
  static std::atomic<bool>* stop_requested_;
};
