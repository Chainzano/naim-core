#pragma once

#include <atomic>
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
