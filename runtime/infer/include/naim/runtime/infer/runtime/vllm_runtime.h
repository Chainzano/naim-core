#pragma once

#include <optional>
#include <string>
#include <sys/types.h>

#include "naim/runtime/infer/platform/infer_signal_service.h"
#include "naim/runtime/infer/runtime/infer_runtime_types.h"

namespace naim::infer {

class VllmRuntime final {
 public:
  VllmRuntime(
      const RuntimeConfig& config,
      std::string started_at,
      InferSignalService& signal_service);

  VllmRuntime(const VllmRuntime&) = delete;
  VllmRuntime& operator=(const VllmRuntime&) = delete;

  int Run();

 private:
  std::string ResolveModelRef() const;
  bool EnsureLocalServerReady(int timeout_sec) const;
  void StopServer();

  RuntimeConfig config_;
  std::string started_at_;
  InferSignalService& signal_service_;
  std::optional<pid_t> child_pid_;
};

}  // namespace naim::infer
