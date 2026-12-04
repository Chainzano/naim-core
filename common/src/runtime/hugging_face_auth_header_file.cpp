#include "naim/runtime/hugging_face_auth_header_file.h"

#include <cstdlib>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#include "naim/runtime/hugging_face_auth.h"

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace naim {

std::unique_ptr<HuggingFaceAuthHeaderFile>
HuggingFaceAuthHeaderFile::CreateIfTokenAvailable() {
  const char* home = std::getenv("HF_HOME");
  if (home == nullptr || *home == '\0') {
    return nullptr;
  }
  const auto token = ReadHuggingFaceToken();
  if (!token.has_value()) {
    return nullptr;
  }
#if defined(_WIN32)
  throw std::runtime_error("Hugging Face HTTP downloads with a token require a Unix host");
#else
  std::string path_template =
      (std::filesystem::temp_directory_path() / "naim-hf-header-XXXXXX").string();
  const int fd = mkstemp(path_template.data());
  if (fd < 0) {
    throw std::runtime_error("failed to create the Hugging Face header file");
  }
  auto header_file = std::make_unique<HuggingFaceAuthHeaderFile>(path_template);
  const std::string header = "Authorization: Bearer " + *token + "\n";
  const bool written =
      fchmod(fd, S_IRUSR | S_IWUSR) == 0 &&
      write(fd, header.data(), header.size()) == static_cast<ssize_t>(header.size());
  close(fd);
  if (!written) {
    throw std::runtime_error("failed to write the Hugging Face header file");
  }
  return header_file;
#endif
}

HuggingFaceAuthHeaderFile::HuggingFaceAuthHeaderFile(std::filesystem::path path)
    : path_(std::move(path)) {}

HuggingFaceAuthHeaderFile::~HuggingFaceAuthHeaderFile() {
  std::error_code error;
  std::filesystem::remove(path_, error);
}

}  // namespace naim
