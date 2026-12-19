#include "naim/control/model/model_library_paths.h"

#include <algorithm>
#include <iterator>
#include <system_error>

namespace naim::controller {

namespace fs = std::filesystem;

std::string ModelLibraryPaths::Normalize(const fs::path& path) {
  return path.lexically_normal().string();
}

bool ModelLibraryPaths::IsUsable(const std::string& path) {
  return path.starts_with("/") && !path.starts_with("/naim/");
}

std::string ModelLibraryPaths::Lexical(const std::string& path) {
  auto text = fs::path(path).lexically_normal().generic_string();
  while (text.size() > 1 && text.back() == '/') {
    text.pop_back();
  }
  return text;
}

bool ModelLibraryPaths::IsWithin(const std::string& path, const std::string& parent) {
  const auto child = Lexical(path);
  const auto root = Lexical(parent);
  return child == root || child.starts_with(root == "/" ? root : root + "/");
}

bool ModelLibraryPaths::Overlap(const std::vector<std::string>& left,
                                const std::vector<std::string>& right) {
  return std::ranges::any_of(left, [&](const std::string& one) {
    return std::ranges::any_of(right, [&](const std::string& other) {
      return IsWithin(one, other) || IsWithin(other, one);
    });
  });
}

bool ModelLibraryPaths::AnyExists(const std::vector<std::string>& paths) {
  return std::ranges::any_of(paths, [](const std::string& path) {
    std::error_code error;
    return fs::exists(path, error) && !error;
  });
}

std::vector<std::string> ModelLibraryPaths::Existing(const std::vector<std::string>& paths) {
  std::vector<std::string> existing;
  std::ranges::copy_if(paths, std::back_inserter(existing), [](const std::string& path) {
    std::error_code error;
    return fs::exists(fs::symlink_status(path, error));
  });
  return existing;
}

std::vector<std::string> ModelLibraryPaths::Files(const std::vector<std::string>& paths) {
  std::vector<std::string> files;
  for (const auto& path : paths) {
    const auto status = fs::symlink_status(path);
    if (!fs::exists(status)) {
      continue;
    }
    if (!fs::is_directory(status)) {
      files.push_back(path);
      continue;
    }
    for (const auto& entry : fs::recursive_directory_iterator(path)) {
      if (!fs::is_directory(entry.symlink_status())) {
        files.push_back(entry.path().string());
      }
    }
  }
  std::ranges::sort(files);
  return files;
}

}  // namespace naim::controller
