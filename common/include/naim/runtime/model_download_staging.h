#pragma once

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <string_view>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

namespace naim {

inline bool ModelDownloadWithinRoot(const std::filesystem::path& target,
                                    const std::filesystem::path& root) {
  if (root.empty() || target.empty()) return false;
  const auto base = std::filesystem::weakly_canonical(std::filesystem::absolute(root));
  const auto file = std::filesystem::weakly_canonical(std::filesystem::absolute(target));
  const auto relative = file.lexically_relative(base);
  return !relative.empty() && relative != "." && *relative.begin() != "..";
}

inline std::string_view ModelDownloadSetting(const char* key) {
  const char* value = std::getenv(key);
  return value ? value : "";
}

inline bool ModelDownloadRootAllowed(
    const std::string& root,
    std::string_view roots = ModelDownloadSetting("NAIM_MODEL_DOWNLOAD_ROOTS")) {
  if (root.find('\0') != std::string::npos || !std::filesystem::path(root).is_absolute())
    return false;
  if (roots.empty()) return true;
  const auto target = std::filesystem::weakly_canonical(root);
  while (!roots.empty()) {
    const auto end = roots.find(';');
    const std::filesystem::path path(roots.substr(0, end));
    if (path.is_absolute()) {
      const auto base = std::filesystem::weakly_canonical(path);
      if (base != base.root_path() && (base == target || ModelDownloadWithinRoot(target, base)))
        return true;
    }
    if (end == roots.npos) break;
    roots.remove_prefix(end + 1);
  }
  return false;
}

inline bool ModelDownloadSourceAllowed(
    std::string_view url,
    std::string_view origins = ModelDownloadSetting("NAIM_MODEL_DOWNLOAD_ORIGINS")) {
  if (std::any_of(url.begin(), url.end(), [](unsigned char ch) {
        return ch < 32 || ch == 127 || ch == '\\';
      })) return false;
  if (url.substr(0, 8) == "file:///") return origins.empty() && url.size() > 8;
  const auto start = url.substr(0, 8) == "https://" ? 8u :
                     url.substr(0, 7) == "http://" ? 7u : 0u;
  if (!start) return false;
  const auto origin = url.substr(0, url.find_first_of("/?#", start));
  if (origin.size() == start || origin.substr(start).find_first_of(" @%;") != url.npos)
    return false;
  if (origins.empty()) return true;
  while (!origins.empty()) {
    const auto end = origins.find(';');
    if (origins.substr(0, end) == origin) return true;
    if (end == origins.npos) break;
    origins.remove_prefix(end + 1);
  }
  return false;
}

inline const char* ModelDownloadRedirectLimit() {
  return ModelDownloadSetting("NAIM_MODEL_DOWNLOAD_ORIGINS").empty() ? "50" : "0";
}

// A file from an earlier attempt has no verified source identity. The next
// attempt starts from an empty staging path and keeps the final file until
// the new transfer succeeds.
class ModelDownloadStaging {
 public:
  ModelDownloadStaging(std::filesystem::path target,
                       const std::filesystem::path& relative_path = {})
      : target_(std::move(target)),
        file_(relative_path.empty() ? target_.filename() : relative_path) {
    std::filesystem::remove(target_.string() + ".part");
    directory_ = CreateDirectory(target_.parent_path());
    file_ = directory_ / file_;
  }

  ModelDownloadStaging(const ModelDownloadStaging&) = delete;
  ModelDownloadStaging& operator=(const ModelDownloadStaging&) = delete;

  ~ModelDownloadStaging() {
    std::error_code error;
    std::filesystem::remove_all(directory_, error);
  }

  const std::filesystem::path& Directory() const { return directory_; }
  const std::filesystem::path& File() const { return file_; }

  std::uintmax_t Publish(const std::optional<std::uintmax_t>& expected_size) const {
    if (!std::filesystem::is_regular_file(file_)) {
      throw std::runtime_error("Model download did not produce the requested file.");
    }
    const auto size = std::filesystem::file_size(file_);
    if (expected_size.has_value() && size != *expected_size) {
      throw std::runtime_error("Model download size does not match the source size.");
    }
    std::filesystem::rename(file_, target_);
    return size;
  }

 private:
  static std::filesystem::path CreateDirectory(const std::filesystem::path& parent) {
    static std::atomic_uint64_t sequence{0};
    const auto timestamp = std::chrono::steady_clock::now().time_since_epoch().count();
    for (int attempt = 0; attempt < 8; ++attempt) {
      auto directory = parent / (".naim-model-download-" + std::to_string(timestamp) + "-" +
                                 std::to_string(sequence.fetch_add(1)));
      if (std::filesystem::create_directory(directory)) {
        return directory;
      }
    }
    throw std::runtime_error("Cannot create a model download directory.");
  }

  std::filesystem::path target_;
  std::filesystem::path directory_;
  std::filesystem::path file_;
};

}  // namespace naim
