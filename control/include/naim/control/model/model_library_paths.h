#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace naim::controller {

// Rules for the host paths of the model library.
class ModelLibraryPaths final {
 public:
  static std::string Normalize(const std::filesystem::path& path);
  // An absolute path of the host. "/naim/..." is a path in a container.
  static bool IsUsable(const std::string& path);
  // True if `path` is `parent` or is in it. It compares the names only.
  static bool IsWithin(const std::string& path, const std::string& parent);
  // True if a path of one list is, holds or is in a path of the other list.
  static bool Overlap(const std::vector<std::string>& left,
                      const std::vector<std::string>& right);
  static bool AnyExists(const std::vector<std::string>& paths);
  // The paths that exist now. A broken symbolic link exists.
  static std::vector<std::string> Existing(const std::vector<std::string>& paths);
  // The files of the paths that exist, with the files of each folder. It does not follow
  // a symbolic link to a folder: the link is a file.
  static std::vector<std::string> Files(const std::vector<std::string>& paths);

 private:
  static std::string Lexical(const std::string& path);
};

}  // namespace naim::controller
