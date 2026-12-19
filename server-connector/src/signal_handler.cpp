#include "naim/connector/signal_handler.h"

#include <csignal>

namespace naim::connector_server {

std::atomic<bool>* SignalHandler::stop_requested_ = nullptr;

void SignalHandler::Install(std::atomic<bool>& stop_requested) {
  stop_requested_ = &stop_requested;
  std::signal(SIGINT, HandleSignal);
  std::signal(SIGTERM, HandleSignal);
}

void SignalHandler::HandleSignal(int) {
  if (stop_requested_ != nullptr) {
    stop_requested_->store(true);
  }
}

}  // namespace naim::connector_server
