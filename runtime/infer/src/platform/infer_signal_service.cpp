#include "naim/runtime/infer/platform/infer_signal_service.h"

#include <csignal>

namespace naim::infer {

InferSignalService* InferSignalService::instance_ = nullptr;

InferSignalService::InferSignalService() = default;

InferSignalService::~InferSignalService() {
  if (instance_ == this) {
    instance_ = nullptr;
  }
}

void InferSignalService::RegisterHandlers() {
  instance_ = this;
  std::signal(SIGINT, &InferSignalService::HandleSignal);
  std::signal(SIGTERM, &InferSignalService::HandleSignal);
  // A client or child that closes its end must fail one write, not end the
  // runtime: the default SIGPIPE action restarted the container and vLLM.
  std::signal(SIGPIPE, SIG_IGN);
}

bool InferSignalService::StopRequested() const {
  return stop_requested_.load();
}

void InferSignalService::HandleSignal(int) {
  if (instance_ != nullptr) {
    instance_->stop_requested_.store(true);
  }
}

}  // namespace naim::infer
