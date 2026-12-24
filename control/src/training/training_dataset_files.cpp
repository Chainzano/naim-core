#include "training_dataset_files.h"

#include <algorithm>
#include <cctype>

#if defined(__linux__)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>

#include "naim/platform/posix_file_descriptor.h"
#endif

namespace naim::controller {
namespace fs = std::filesystem;

bool ValidRunId(const std::string &id) {
  return !id.empty() && id.size() <= 128 &&
         std::all_of(id.begin(), id.end(), [](unsigned char c) {
           return std::isalnum(c) || c == '-' || c == '_';
         });
}

#if defined(__linux__)
namespace {
using Descriptor = platform::PosixFileDescriptor;

// Only the configured root may contain symbolic links. Pin each parent
// until the next component has been checked.
void Descend(Descriptor &parent, const fs::path &name, bool create) {
  if (name.empty() || name == "." || name == ".." || name.has_parent_path() ||
      name.native().find('\0') != std::string::npos)
    throw DatasetPathPolicyError(
        "Use a dataset path without '.' or '..' components or null characters.");
  if (create && mkdirat(parent.Get(), name.c_str(), 0700) != 0 &&
      errno != EEXIST)
    throw std::runtime_error("Cannot create dataset directory.");
  Descriptor next(
      openat(parent.Get(), name.c_str(),
             O_PATH | O_NOFOLLOW | O_CLOEXEC | (create ? O_DIRECTORY : 0)));
  struct stat info{};
  if (next.Get() < 0 || fstat(next.Get(), &info) != 0)
    throw DatasetPathError(
        "Check that the dataset path exists and the controller can read it.");
  if (!(S_ISDIR(info.st_mode) || (S_ISREG(info.st_mode) && info.st_nlink == 1)))
    throw DatasetPathPolicyError(
        "Use directories and regular dataset files. Replace symbolic links and "
        "files with multiple hard links with ordinary copies.");
  parent.Swap(next);
}

// C++ streams reopen the pinned inode without resolving the request path again.
fs::path DescriptorPath(const Descriptor &fd) {
  return fs::path("/proc/self/fd") / std::to_string(fd.Get());
}
}  // namespace
#endif

LocalDataset OpenDataset(const fs::path &root, const fs::path &source,
                         DatasetUse use) {
#if defined(__linux__)
  if (root.empty()) throw DatasetPathError("Configure the controller artifacts root.");
  auto relative = source.is_absolute()
                      ? source.lexically_relative(fs::absolute(root).lexically_normal())
                      : fs::path{};
  if (!relative.empty() && relative.filename().empty())
    relative = relative.parent_path();
  const std::vector<fs::path> parts(relative.begin(), relative.end());
  const bool prepared = use == DatasetUse::Inspect && parts.size() == 3 &&
                        parts.front() == "training-datasets" &&
                        ValidRunId(parts[1].string()) &&
                        parts.back() == "train.jsonl";
  if (parts.empty() ||
      (parts.front() != "training-dataset-sources" && !prepared))
    throw DatasetPathPolicyError(
        use == DatasetUse::Prepare
            ? "Copy the approved source into <artifacts_root>/training-dataset-sources/ "
              "on the controller. Use its absolute path."
            : "For controller inspection, use an absolute path under "
              "<artifacts_root>/training-dataset-sources/ or the absolute path "
              "to <artifacts_root>/training-datasets/<name>/train.jsonl.");

  Descriptor current(open(root.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
  for (const auto &part : parts) Descend(current, part, false);
  struct stat info{};
  if (fstat(current.Get(), &info) != 0)
    throw DatasetPathError("Cannot read dataset metadata.");
  LocalDataset result;
  result.directory = S_ISDIR(info.st_mode);
  if (result.directory) {
    if (prepared)
      throw DatasetPathPolicyError(
          "Use the train.jsonl file produced by dataset preparation.");
    if (use == DatasetUse::Prepare) {
      for (const auto &entry : fs::directory_iterator(DescriptorPath(current)))
        result.children.push_back(source / entry.path().filename());
    }
  } else {
    result.bytes = info.st_size;
    result.input.open(DescriptorPath(current));
    if (!result.input) throw DatasetPathError("Cannot open the dataset.");
    result.input.exceptions(std::ios::badbit);
  }
  return result;
#else
  throw DatasetPathError("Local dataset access requires a Linux controller.");
#endif
}

void PublishDataset(const fs::path &root, const std::string &name,
                    const std::function<bool(std::ostream &)> &write_rows) {
#if defined(__linux__)
  Descriptor parent(open(root.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
  Descend(parent, "training-datasets", true);
  Descend(parent, name, true);
  const auto directory = DescriptorPath(parent);
  const auto target = directory / "train.jsonl";
  const auto status = fs::symlink_status(target);
  if (fs::exists(status) && !fs::is_regular_file(status))
    throw DatasetPathError("Expected a regular dataset output file.");
  auto temporary = (directory / ".train-XXXXXX").string();
  Descriptor file(mkostemp(temporary.data(), O_CLOEXEC));
  if (file.Get() < 0)
    throw std::runtime_error("Cannot stage the prepared dataset.");
  try {
    std::ofstream output;
    output.exceptions(std::ios::badbit | std::ios::failbit);
    output.open(DescriptorPath(file));
    const bool publish = write_rows(output);
    output.close();
    if (publish)
      fs::rename(temporary, target);
    else
      fs::remove(temporary);
  } catch (...) {
    std::error_code ignored;
    fs::remove(temporary, ignored);
    throw;
  }
#else
  throw DatasetPathError("Dataset preparation requires a Linux controller.");
#endif
}
}  // namespace naim::controller
