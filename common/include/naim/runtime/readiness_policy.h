#pragma once

#include <string_view>

namespace naim {

inline bool RuntimeRequiresWorkerTopology(std::string_view engine,
                                          std::string_view distributed_backend,
                                          bool has_external_replicas) {
  return engine != "vllm" || distributed_backend != "mp" ||
         has_external_replicas;
}

} // namespace naim
