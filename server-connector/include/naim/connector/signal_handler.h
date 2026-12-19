#pragma once

#include <atomic>

namespace naim::connector_server {

class SignalHandler final {
 public:
  static void Install(std::atomic<bool>& stop_requested);

 private:
  static void HandleSignal(int signal_number);
  static std::atomic<bool>* stop_requested_;
};

}  // namespace naim::connector_server
