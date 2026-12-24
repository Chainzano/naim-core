#pragma once

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace naim::hostd {

// An unset option keeps the installation's existing mount policy. Setting it
// enables validation against the local defaults and any additional roots.
class HostdMountRoots final {
 public:
  HostdMountRoots(const char* setting, std::initializer_list<std::filesystem::path> defaults)
      : setting_(setting) {
    const char* configured = std::getenv(setting);
    enabled_ = configured != nullptr;
    if (!enabled_) return;
    for (const auto& path : defaults) {
      if (!path.empty()) Add(path);
    }
#if defined(_WIN32)
    constexpr std::string_view separators = ";";
#else
    constexpr std::string_view separators = ":;";
#endif
    const std::string_view list(configured);
    for (std::size_t begin = 0; begin < list.size();) {
      const auto end = std::min(list.find_first_of(separators, begin), list.size());
      Add(std::filesystem::path(list.substr(begin, end - begin)));
      begin = end + 1;
    }
  }

  bool Enabled() const { return enabled_; }

  void Validate(const std::filesystem::path& path) const {
    if (!Enabled()) return;
    if (path.is_absolute()) {
      const auto lexical = path.lexically_normal();
      const auto canonical = std::filesystem::weakly_canonical(path);
      const auto in_root = [&](const auto& candidate, const bool resolved) {
        return std::any_of(roots_.begin(), roots_.end(), [&](const auto& root) {
          const auto relative = candidate.lexically_relative(resolved ? root.second : root.first);
          return !relative.empty() && !relative.is_absolute() && *relative.begin() != "..";
        });
      };
      if (in_root(lexical, false) && in_root(canonical, true)) return;
    }
    throw std::runtime_error(std::string("Mount source is outside the roots allowed by ") + setting_);
  }

 private:
  void Add(const std::filesystem::path& path) {
    const auto lexical = path.lexically_normal();
    if (!lexical.is_absolute() || lexical == lexical.root_path()) {
      throw std::runtime_error(std::string("Invalid absolute mount directory in ") + setting_);
    }
    const auto canonical = std::filesystem::weakly_canonical(path);
    if (canonical == canonical.root_path()) {
      throw std::runtime_error(std::string("Mount directory resolves to the host root in ") + setting_);
    }
    roots_.emplace_back(lexical, canonical);
  }

  const char* setting_;
  bool enabled_ = false;
  std::vector<std::pair<std::filesystem::path, std::filesystem::path>> roots_;
};

}  // namespace naim::hostd
