#pragma once

#include <string>

namespace naim::hostd {

class HostdFileSupport final {
 public:
  void WriteTextFile(const std::string& path, const std::string& contents) const;
  // Publish a snapshot on a shared disk without following links.
  void WriteStateSnapshot(const std::string& path, const std::string& contents) const;
  void RemoveFileIfExists(const std::string& path) const;
  void EnsureParentDirectory(const std::string& path) const;
};

}  // namespace naim::hostd
