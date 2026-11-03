#include "naim/execution/task_copy.h"
#include "naim/execution/binary_codec.h"
#include <algorithm>
#include <stdexcept>
#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace naim::execution {
#if !defined(_WIN32)
namespace {
bool within(const std::filesystem::path &path,
            const std::filesystem::path &parent) {
  const auto relative = path.lexically_relative(parent);
  return path == parent ||
         (!relative.empty() && !relative.is_absolute() &&
          std::none_of(relative.begin(), relative.end(),
                       [](const auto &part) { return part == ".."; }));
}
} // namespace
#endif
TaskCopyResult create_task_copy(const std::filesystem::path &source,
                                const std::filesystem::path &destination,
                                const std::filesystem::path &visible_workspace,
                                const TaskFilePolicy &source_policy,
                                TaskCopyLimits limits) {
#if !defined(_WIN32)
  const auto no_null = [](const std::filesystem::path &path) {
    return path.native().find('\0') == std::string::npos;
  };
  if (!source.is_absolute() || !destination.is_absolute() ||
      !visible_workspace.is_absolute() || !no_null(source) ||
      !no_null(destination) || !no_null(visible_workspace) ||
      source != std::filesystem::canonical(source) ||
      destination != destination.lexically_normal() ||
      visible_workspace != visible_workspace.lexically_normal() ||
      destination.parent_path() !=
          std::filesystem::canonical(destination.parent_path()) ||
      within(source, destination) || within(destination, source) ||
      !limits.file_bytes || !limits.total_bytes || !limits.entries ||
      !limits.depth || limits.manifest_bytes < 2)
    throw std::invalid_argument(
        "A task copy needs exact disjoint roots and bounded storage");
  struct stat parent{}, original{};
  if (::lstat(destination.parent_path().c_str(), &parent) != 0 ||
      !S_ISDIR(parent.st_mode) || parent.st_uid != ::geteuid() ||
      (parent.st_mode & 0077) != 0 || ::lstat(source.c_str(), &original) != 0 ||
      !S_ISDIR(original.st_mode))
    throw std::invalid_argument(
        "The task destination needs a private owner parent");
  if (::mkdir(destination.c_str(), 0700) != 0)
    throw std::runtime_error(
        "The task copy already exists or cannot be created");
  TaskCopyResult result;
  std::vector<std::pair<std::filesystem::path, unsigned>> directories;
  try {
    std::size_t metadata_bytes = 2;
    TaskFile::visit_entries(
        source, ".", source_policy, [&](const TaskFileEntry &entry) {
          if (result.entries.size() >= limits.entries ||
              entry.depth > limits.depth)
            throw std::runtime_error(
                "The task copy exceeds its entry or depth policy");
          const auto relative = entry.path.lexically_relative(source);
          Json record{{"pathBase64", encode_binary_base64(relative.native())},
                      {"mode", entry.mode}};
          const auto target = destination / relative;
          if (entry.kind == TaskFileKind::Directory) {
            if (!std::filesystem::create_directory(target))
              throw std::runtime_error("A task copy directory already exists");
            directories.emplace_back(target, entry.mode);
            record["kind"] = "directory";
          } else if (entry.kind == TaskFileKind::Regular) {
            const TaskFile input(source, relative, source_policy);
            const auto size = input.size();
            if (size > limits.file_bytes ||
                size > limits.total_bytes - result.bytes)
              throw std::runtime_error(
                  "The task copy exceeds its file or total byte policy");
            const auto available =
                std::filesystem::space(destination).available;
            if (available < limits.reserve_bytes ||
                size > available - limits.reserve_bytes)
              throw std::runtime_error("The task copy cannot preserve the "
                                       "configured free disk reserve");
            input.copy_to_private(target, limits.file_bytes);
            TaskFilePolicy copy_policy;
            copy_policy.cancellation = source_policy.cancellation;
            const TaskFile copied(destination, relative, copy_policy);
            if (copied.size() != size)
              throw std::runtime_error(
                  "A source file changed during task copy creation");
            record["kind"] = "file";
            record["size"] = size;
            record["mode"] = copied.mode();
            record["sha256"] = copied.content_sha256(limits.file_bytes);
            result.bytes += size;
          } else if (entry.kind == TaskFileKind::SymbolicLink) {
            auto link = entry.link_target;
            if (link.is_absolute() && within(link.lexically_normal(), source))
              link = visible_workspace /
                     link.lexically_normal().lexically_relative(source);
            std::filesystem::create_symlink(link, target);
            record["kind"] = "symlink";
            record["targetBase64"] =
                encode_binary_base64(entry.link_target.native());
            record["copyTargetBase64"] = encode_binary_base64(link.native());
          } else {
            record["kind"] = "unavailable";
            record["reason"] =
                "Host IPC or device access needs a separate resource grant";
            ++result.unavailable_entries;
          }
          const auto charge = record.dump().size() + 1;
          if (charge > limits.manifest_bytes -
                           std::min(metadata_bytes, limits.manifest_bytes))
            throw std::runtime_error(
                "The task copy manifest exceeds its storage policy");
          metadata_bytes += charge;
          result.entries.push_back(std::move(record));
          return true;
        });
    if (source_policy.cancellation.stop_requested())
      throw std::runtime_error("The file action was stopped");
    for (auto item = directories.rbegin(); item != directories.rend(); ++item)
      if (::chmod(item->first.c_str(), item->second) != 0)
        throw std::runtime_error(
            "The private task directory mode could not be retained");
    struct stat after{};
    if (::lstat(source.c_str(), &after) != 0 ||
        original.st_dev != after.st_dev || original.st_ino != after.st_ino ||
        !S_ISDIR(after.st_mode))
      throw std::runtime_error(
          "The source root changed during task copy creation");
    return result;
  } catch (...) {
    // Only this unpublished tree changes. Parents precede their children.
    for (const auto &[directory, mode] : directories) {
      (void)mode;
      ::chmod(directory.c_str(), 0700);
    }
    std::error_code ignored;
    // This new private tree has not been published or given to a process.
    std::filesystem::remove_all(destination, ignored);
    throw;
  }
#else
  (void)source;
  (void)destination;
  (void)visible_workspace;
  (void)source_policy;
  (void)limits;
  throw std::runtime_error(
      "Native task copy creation is unavailable on this platform");
#endif
}
} // namespace naim::execution
