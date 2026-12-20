#pragma once

#include <string>
#include <vector>

namespace naim::controller {

// The tools of the model library. A tool without a value is searched for in its
// usual places.
struct ModelToolSettings {
  std::string python;
  std::string convert_script;
  std::string quantize;
  std::string vllm_fp8_calibrator;
  // More folders with models on this computer.
  std::vector<std::string> library_roots;
};

}  // namespace naim::controller
