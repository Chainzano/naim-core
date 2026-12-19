#pragma once

#include <array>
#include <string>
#include <string_view>

namespace naim::controller {

// The quantizations that the model library knows.
class ModelQuantization final {
 public:
  static constexpr std::string_view kFullPrecision = "FP16";
  static constexpr std::array<std::string_view, 5> kGguf = {kFullPrecision, "Q8_0", "Q5_K_M",
                                                            "Q4_K_M", "IQ4_NL"};
  static constexpr std::string_view kVllmFp8Scale = "VLLM_FP8_SCALES";

  // True for each name of the FP8 scale files of vLLM.
  static bool IsVllmFp8Scale(const std::string& quantization);
};

}  // namespace naim::controller
