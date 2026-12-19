#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>
#include <system_error>

// A new folder for the files of one test. A fixture has it as its first member:
// then the store closes its files before the folder is deleted.
class TestFolder final {
 public:
  explicit TestFolder(const std::string& name)
      : path(std::filesystem::temp_directory_path() /
             ("naim-" + name + "-" +
              std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
              std::to_string(next_++))) {
    std::filesystem::create_directories(path);
  }
  ~TestFolder() {
    std::error_code error;
    std::filesystem::remove_all(path, error);
  }
  TestFolder(const TestFolder&) = delete;
  TestFolder& operator=(const TestFolder&) = delete;

  std::string DatabasePath() const { return (path / "controller.sqlite").string(); }

  const std::filesystem::path path;

 private:
  static inline std::atomic<int> next_ = 0;
};
