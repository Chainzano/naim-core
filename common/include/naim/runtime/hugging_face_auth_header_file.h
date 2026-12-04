#pragma once

#include <filesystem>
#include <memory>

namespace naim {

// A private file with the Hugging Face authorization header for curl
// (`-H @<path>`). The token never enters argv. The destructor removes the file.
class HuggingFaceAuthHeaderFile final {
 public:
  // Returns null when this service has no Hugging Face token.
  static std::unique_ptr<HuggingFaceAuthHeaderFile> CreateIfTokenAvailable();

  explicit HuggingFaceAuthHeaderFile(std::filesystem::path path);
  ~HuggingFaceAuthHeaderFile();
  HuggingFaceAuthHeaderFile(const HuggingFaceAuthHeaderFile&) = delete;
  HuggingFaceAuthHeaderFile& operator=(const HuggingFaceAuthHeaderFile&) = delete;

  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

}  // namespace naim
