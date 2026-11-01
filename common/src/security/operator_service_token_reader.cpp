#include "naim/security/operator_service_token_reader.h"

#include <cerrno>
#include <cstdlib>
#include <stdexcept>

#include <openssl/crypto.h>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "naim/platform/posix_file_descriptor.h"

namespace naim::security {

bool OperatorServiceTokenReader::Matches(
    std::string_view provided, std::string_view expected) const noexcept {
  return expected.size() >= 32 && expected.size() <= 4096 &&
         provided.size() == expected.size() &&
         CRYPTO_memcmp(provided.data(), expected.data(), expected.size()) == 0;
}

// The key is an operator file, not a model parameter or inherited raw secret.
// The isolated runtime has no empty-token or user-session fallback.
std::string OperatorServiceTokenReader::Read(const std::filesystem::path& path) const {
#if defined(_WIN32)
  (void)path;
  throw std::runtime_error("Operator service token files require the Linux runtime");
#else
  const auto fail = []() -> void {
    throw std::runtime_error("Operator service token file is unavailable");
  };
  if (!path.is_absolute() || path.filename().empty()) fail();
  platform::PosixFileDescriptor directory(::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  if (directory.Get() < 0) fail();
  for (const auto& part : path.parent_path().relative_path()) {
    if (part.empty() || part == "." || part == "..") fail();
    platform::PosixFileDescriptor next(::openat(directory.Get(), part.c_str(),
        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    struct stat state{};
    if (next.Get() < 0 || ::fstat(next.Get(), &state) != 0 ||
        !S_ISDIR(state.st_mode) || state.st_uid != 0 || (state.st_mode & 0022) != 0) fail();
    directory.Swap(next);
  }
  platform::PosixFileDescriptor file(::openat(directory.Get(), path.filename().c_str(),
      O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
  struct stat state{};
  if (file.Get() < 0 || ::fstat(file.Get(), &state) != 0 || !S_ISREG(state.st_mode) ||
      state.st_uid != 0 || (state.st_mode & 0027) != 0 || state.st_size > 4097) fail();
  std::string token;
  char buffer[1024];
  while (token.size() <= 4096) {
    const auto count = ::read(file.Get(), buffer, sizeof(buffer));
    if (count < 0 && errno == EINTR) continue;
    if (count < 0) fail();
    if (count == 0) break;
    token.append(buffer, static_cast<std::size_t>(count));
  }
  if (!token.empty() && token.back() == '\n') token.pop_back();
  if (!token.empty() && token.back() == '\r') token.pop_back();
  if (token.size() < 32 || token.size() > 4096 ||
      token.find_first_not_of(
          "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_+/=") != std::string::npos) fail();
  return token;
#endif
}

std::filesystem::path OperatorServiceTokenReader::KnowledgeFileFromEnvironment()
    const {
  const char* path = std::getenv("NAIM_KNOWLEDGE_SERVICE_TOKEN_FILE");
  if (path == nullptr || *path == '\0') {
    throw std::runtime_error("A Knowledge Vault service token file is required");
  }
  return path;
}

std::string OperatorServiceTokenReader::KnowledgeFromEnvironment() const {
  return Read(KnowledgeFileFromEnvironment());
}

std::string OperatorServiceTokenReader::VoiceForPlane(std::string_view plane) const {
  if (plane.empty() || plane.find_first_not_of(
          "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") != std::string_view::npos) {
    throw std::runtime_error("A trusted Voice Maker plane is required");
  }
  // Only an operator can admit this plane directory. A model request cannot
  // select a key filename or reuse a process-global key for a foreign plane.
  return Read(std::filesystem::path("/etc/naim/voice-maker") /
              std::string(plane) / "active" / "token");
}

}  // namespace naim::security
