#pragma once

#include <filesystem>

namespace naim::controller {

// Configured places of the llama.cpp model conversion tools. The program that
// owns the model library gives them. The environment variables have priority.
// If a tool is not in its configured place, the repository build folder is
// searched.
struct LlamaCppToolPaths {
  // Folder with convert_hf_to_gguf.py (the llama.cpp source tree).
  std::filesystem::path source_tree;
  // Folder with the llama-quantize executable.
  std::filesystem::path quantize_dir;
};

}  // namespace naim::controller
