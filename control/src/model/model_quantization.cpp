#include "naim/control/model/model_quantization.h"

#include <cctype>

namespace naim::controller {

bool ModelQuantization::IsVllmFp8Scale(const std::string& quantization) {
  std::string name;
  for (const unsigned char letter : quantization) {
    if (!std::isspace(letter)) {
      name += letter == '-' || letter == '/' ? '_' : static_cast<char>(std::tolower(letter));
    }
  }
  return name == "vllm_fp8_scales" || name == "fp8_scales" || name == "fp8_scale_artifact";
}

}  // namespace naim::controller
