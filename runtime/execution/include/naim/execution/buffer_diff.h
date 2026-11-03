#pragma once
#include "naim/execution/code_buffer.h"
#include "naim/execution/json.h"
#include "naim/execution/process_session.h"
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <stop_token>

namespace naim::execution {
// The owner must enforce an observational filesystem/network scope for the
// captured buffers. A resource label alone does not establish confinement.
using BufferDiffAdmission = std::function<ProcessLaunch(const ProcessLaunch &)>;
struct BufferDiffPolicy {
  std::size_t input_bytes = 8 * 1024 * 1024;
  std::size_t patch_bytes = 512 * 1024;
  std::chrono::milliseconds runtime{5000};
  std::stop_token cancellation;
};
// Head supplies a fixed trusted Git executable and a new folder in its private
// storage. Only the two captured byte buffers reach Git. No repository,
// configuration, external diff driver, shell, pager or text converter is used.
// Patch bytes use Base64; a display must not silently replace invalid UTF-8.
Json compare_buffer_versions(const std::filesystem::path &new_private_folder,
                             const std::filesystem::path &git_executable,
                             const FileVersion &before,
                             const FileVersion &after,
                             const BufferDiffAdmission &admission,
                             BufferDiffPolicy policy = {});
} // namespace naim::execution
