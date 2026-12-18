#include <ggml-backend.h>

#include <iostream>
#include <stdexcept>
#include <string>

#include "naim/runtime/infer/runtime/llama_library_engine.h"

int main(int argc, char **argv) {
  try {
    if (argc < 2 || argc > 3)
      throw std::runtime_error(
          "Pass a local GGUF model path and optional --expect-unavailable.");
    naim::infer::RuntimeConfig config;
    config.gpu_backend = "vulkan";
    config.llama_gpu_layers = 99;
    config.llama_ctx_size = 256;
    config.llama_threads = 2;
    const nlohmann::json model = {{"cached_runtime_model_path", argv[1]}};
    if (argc == 3 && std::string(argv[2]) == "--expect-unavailable") {
      try {
        naim::infer::LlamaLibraryEngine unavailable(config, model);
      } catch (const std::runtime_error &error) {
        if (std::string(error.what()).find("CPU fallback is disabled") !=
            std::string::npos) {
          std::cout << "Vulkan unavailable: refused CPU fallback\n";
          return 0;
        }
        throw;
      }
      throw std::runtime_error("Inference accepted a missing Vulkan driver.");
    }
    naim::infer::LlamaLibraryEngine engine(config, model);
    const auto backend = ggml_backend_reg_by_name("Vulkan");
    if (!backend || ggml_backend_reg_dev_count(backend) == 0)
      throw std::runtime_error("The Vulkan backend was not loaded.");
    std::string streamed;
    const auto result = engine.GenerateTextStream(
        "Once upon a time", 4,
        [&](const std::string &piece) { streamed += piece; });
    if (result.prompt_tokens <= 0 || result.completion_tokens <= 0 ||
        result.text != streamed)
      throw std::runtime_error(
          "Vulkan inference did not return ordered output tokens.");
    config.llama_gpu_layers = 0;
    bool refused = false;
    try {
      naim::infer::LlamaLibraryEngine invalid(config, model);
    } catch (const std::runtime_error &) {
      refused = true;
    }
    if (!refused)
      throw std::runtime_error("Vulkan accepted CPU-only layer placement.");
    std::cout << "Vulkan device: "
              << ggml_backend_dev_description(
                     ggml_backend_reg_dev_get(backend, 0))
              << "; generated tokens: " << result.completion_tokens << '\n';
    return 0;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
