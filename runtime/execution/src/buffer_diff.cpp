#include "naim/execution/buffer_diff.h"
#include "naim/execution/binary_codec.h"
#include "naim/execution/detail/path_codec.h"
#include "naim/execution/process_session.h"
#include "naim/execution/task_files.h"
#include "naim/execution/workspace_file_protocol.h"
#include <algorithm>
#include <atomic>
#include <mutex>
#include <stdexcept>
#if defined(_WIN32)
#include "naim/execution/detail/windows_support.h"
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace naim::execution {
Json compare_buffer_versions(const std::filesystem::path &folder,
                             const std::filesystem::path &git_executable,
                             const FileVersion &before,
                             const FileVersion &after,
                             const BufferDiffAdmission &admission,
                             BufferDiffPolicy policy) {
  if (!policy.input_bytes || policy.input_bytes > 512ULL * 1024 * 1024 ||
      !policy.patch_bytes || policy.patch_bytes > 32ULL * 1024 * 1024 ||
      policy.runtime.count() <= 0 || policy.runtime > std::chrono::minutes(5) ||
      before.revision.empty() || after.revision.empty() ||
      (before.revision == after.revision && before != after) ||
      (!before.exists && !before.bytes.empty()) ||
      (!after.exists && !after.bytes.empty()))
    throw std::invalid_argument(
        "A diff needs exact versions and bounded execution policy");
  Json result{
      {"status", "ok"},
      {"changed", before.exists != after.exists || before.bytes != after.bytes},
      {"beforeRevision", before.revision},
      {"afterRevision", after.revision},
      {"beforeExists", before.exists},
      {"afterExists", after.exists},
      {"beforeBytes", before.bytes.size()},
      {"afterBytes", after.bytes.size()},
      {"policy",
       {{"inputBytes", policy.input_bytes},
        {"patchBytes", policy.patch_bytes},
        {"runtimeMs", policy.runtime.count()}}}};
  const auto fail = [&](const char *status, const char *code,
                        const std::string &message) {
    result["status"] = status;
    result["code"] = code;
    result["message"] = message;
    return result;
  };
  if (before.bytes.size() > policy.input_bytes ||
      after.bytes.size() > policy.input_bytes)
    return fail("error", "diff_input_limit",
                "The captured file exceeds the exposed diff input policy");
  result["beforeSha256"] = workspace_file_content_sha256(before.bytes);
  result["afterSha256"] = workspace_file_content_sha256(after.bytes);
  if (policy.cancellation.stop_requested())
    return fail("cancelled", "diff_cancelled",
                "The diff was cancelled before execution");
  if (!result.at("changed").get<bool>()) {
    result["patchBase64"] = "";
    return result;
  }
  if (!admission)
    return fail("unavailable", "diff_admission_unavailable",
                "This owner has no authorized read-only diff execution scope");
  if (!folder.is_absolute() || folder != folder.lexically_normal() ||
      folder.native().find(std::filesystem::path::value_type{}) !=
          std::string::npos ||
      !git_executable.is_absolute() ||
      git_executable.native().find(std::filesystem::path::value_type{}) !=
          std::string::npos)
    throw std::invalid_argument(
        "Diff storage and executable paths must be literal absolute paths");
#if defined(_WIN32)
  auto parent = detail::windows::open_directory(folder.parent_path());
  detail::windows::require_private(parent.get());
  if (!std::filesystem::is_regular_file(git_executable))
    return fail("unavailable", "diff_executable_unavailable",
                "The trusted Git diff utility is unavailable on this owner");
  detail::windows::PrivateSecurity security;
  if (!CreateDirectoryW(folder.c_str(), security.attributes()))
    throw std::runtime_error(
        "The new diff folder already exists or cannot be created");
#else
  struct stat parent{};
  if (::lstat(folder.parent_path().c_str(), &parent) != 0 ||
      !S_ISDIR(parent.st_mode) || parent.st_uid != ::geteuid() ||
      (parent.st_mode & 0077) != 0 ||
      std::filesystem::canonical(folder.parent_path()) != folder.parent_path())
    throw std::invalid_argument("Diff storage requires a private owner folder");
  if (!std::filesystem::is_regular_file(git_executable) ||
      ::access(git_executable.c_str(), X_OK) != 0)
    return fail("unavailable", "diff_executable_unavailable",
                "The trusted Git diff utility is unavailable on this owner");
  if (::mkdir(folder.c_str(), 0700) != 0)
    throw std::runtime_error(
        "The new diff folder already exists or cannot be created");
#endif
  struct Cleanup {
    std::filesystem::path path;
    ~Cleanup() {
      std::error_code error;
      std::filesystem::remove_all(path, error);
    }
  } cleanup{folder};
  TaskFile::write(folder, "original", before.bytes, {});
  TaskFile::write(folder, "task", after.bytes, {});
  ProcessLaunch launch;
  launch.executable = git_executable;
  launch.arguments = {"--no-pager",    "diff",          "--no-index",
                      "--no-ext-diff", "--no-textconv", "--no-color",
                      "--no-renames",  "--binary",      "--",
                      "original",      "task"};
  launch.working_directory = folder;
  launch.output_path = folder / "output";
  launch.output_capacity = 65536;
  launch.runtime_limit = policy.runtime;
  launch.resource_access = ProcessResourceAccess::Observe;
  // The capture path is canonical. An empty first ceiling entry tells Git
  // not to resolve it through ancestors outside this observational scope.
  launch.environment = {{"LC_ALL", "C"},
                        {"HOME", detail::path_bytes(folder)},
                        {"GIT_CONFIG_NOSYSTEM", "1"},
#if defined(_WIN32)
                        {"GIT_CEILING_DIRECTORIES",
                         ";" + detail::path_bytes(folder.parent_path())},
                        {"GIT_CONFIG_SYSTEM", "NUL"},
                        {"GIT_CONFIG_GLOBAL", "NUL"},
#else
                        {"GIT_CEILING_DIRECTORIES",
                         ":" + detail::path_bytes(folder.parent_path())},
                        {"GIT_CONFIG_SYSTEM", "/dev/null"},
                        {"GIT_CONFIG_GLOBAL", "/dev/null"},
#endif
                        {"GIT_ATTR_NOSYSTEM", "1"}};
  auto admitted = admission(launch);
  if (admitted.resource_access != ProcessResourceAccess::Observe)
    throw std::runtime_error(
        "Diff admission did not retain the observational resource scope");
  admitted.output_path = launch.output_path;
  admitted.output_capacity = launch.output_capacity;
  admitted.mode = ProcessMode::Pipe;
  admitted.runtime_limit =
      admitted.runtime_limit.count() > 0
          ? std::min(admitted.runtime_limit, policy.runtime)
          : policy.runtime;
  if (policy.cancellation.stop_requested())
    return fail("cancelled", "diff_cancelled",
                "The diff was cancelled before launch");
  std::string patch;
  std::mutex patch_mutex;
  std::atomic<bool> overflow{false};
  ProcessState state;
  bool cancelled = false;
  bool stop_sent = false;
  {
    ProcessSession process(admitted, [&](std::string_view bytes) {
      std::lock_guard lock(patch_mutex);
      if (bytes.size() > policy.patch_bytes - patch.size())
        overflow = true;
      else if (!overflow)
        patch += bytes;
      return std::string{};
    });
    process.CloseInput();
    do {
      state = process.Wait(std::chrono::milliseconds(20));
      cancelled = policy.cancellation.stop_requested();
      if ((cancelled || overflow) && !stop_sent &&
          (!state.exited || !state.output_closed)) {
        try {
          process.Terminate();
        } catch (const std::exception &) {
          // Native exit and the last pipe drain can race with cancellation.
          // A completed real owner needs no signal. A live failure stays an
          // error; it must not be reported as a successful stop.
          state = process.Wait(std::chrono::milliseconds(50));
          if (!state.exited || !state.output_closed)
            throw;
        }
        stop_sent = true;
      }
    } while (!state.exited || !state.output_closed);
  }
  if (cancelled)
    return fail(
        "cancelled", "diff_cancelled",
        "The diff was cancelled; captured source versions were not changed");
  if (overflow)
    return fail("error", "diff_output_limit",
                "The complete patch exceeds the exposed diff output policy; no "
                "partial patch is presented as complete");
  if (state.runtime_expired)
    return fail("error", "diff_time_limit",
                "The diff exceeded its exposed execution time policy");
  if (!state.output_error.empty() || !state.observer_error.empty() ||
      !state.exit_code || (*state.exit_code != 0 && *state.exit_code != 1)) {
    if (state.exit_code)
      result["exitCode"] = *state.exit_code;
    result["diagnosticBase64"] = encode_binary_base64(patch.substr(0, 4096));
    result["outputError"] = state.output_error;
    result["observerError"] = state.observer_error;
    return fail("error", "diff_failed",
                "The trusted Git utility did not produce a complete diff");
  }
  result["patchBase64"] = encode_binary_base64(patch);
  result["patchBytes"] = patch.size();
  return result;
}
} // namespace naim::execution
