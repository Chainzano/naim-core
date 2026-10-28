#pragma once

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <openssl/crypto.h>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace naim::security {

inline bool ServiceTokenMatches(std::string_view provided, std::string_view expected) {
  return expected.size() >= 32 && expected.size() <= 4096 &&
         provided.size() == expected.size() &&
         CRYPTO_memcmp(provided.data(), expected.data(), expected.size()) == 0;
}

// The key is an operator file, not a model parameter or inherited raw secret.
// The isolated runtime has no empty-token or user-session fallback.
inline std::string ReadOperatorServiceToken(const std::filesystem::path& path) {
#if defined(_WIN32)
  (void)path;
  throw std::runtime_error("Operator service token files require the Linux runtime");
#else
  struct Descriptor {
    int value = -1;
    explicit Descriptor(int fd) : value(fd) {}
    ~Descriptor() { if (value >= 0) ::close(value); }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
  };
  const auto fail = []() -> void {
    throw std::runtime_error("Operator service token file is unavailable");
  };
  if (!path.is_absolute() || path.filename().empty()) fail();
  Descriptor directory(::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  if (directory.value < 0) fail();
  for (const auto& part : path.parent_path().relative_path()) {
    if (part.empty() || part == "." || part == "..") fail();
    Descriptor next(::openat(directory.value, part.c_str(),
                            O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    struct stat state{};
    if (next.value < 0 || ::fstat(next.value, &state) != 0 ||
        !S_ISDIR(state.st_mode) || state.st_uid != 0 || (state.st_mode & 0022) != 0) fail();
    std::swap(directory.value, next.value);
  }
  Descriptor file(::openat(directory.value, path.filename().c_str(),
                          O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
  struct stat state{};
  if (file.value < 0 || ::fstat(file.value, &state) != 0 || !S_ISREG(state.st_mode) ||
      state.st_uid != 0 || (state.st_mode & 0027) != 0 || state.st_size > 4097) fail();
  std::string token;
  char buffer[1024];
  while (token.size() <= 4096) {
    const auto count = ::read(file.value, buffer, sizeof(buffer));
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

inline std::string KnowledgeServiceTokenFromEnvironment() {
  const char* path = std::getenv("NAIM_KNOWLEDGE_SERVICE_TOKEN_FILE");
  if (path == nullptr || *path == '\0') {
    throw std::runtime_error("A Knowledge Vault service token file is required");
  }
  return ReadOperatorServiceToken(path);
}

inline std::string VoiceMakerServiceTokenForPlane(std::string_view plane) {
  if (plane.empty() || plane.find_first_not_of(
          "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") != std::string_view::npos) {
    throw std::runtime_error("A trusted Voice Maker plane is required");
  }
  // Only an operator can admit this plane directory. A model request cannot
  // select a key filename or reuse a process-global key for a foreign plane.
  return ReadOperatorServiceToken(std::filesystem::path("/etc/naim/voice-maker") /
                                  std::string(plane) / "active" / "token");
}

}  // namespace naim::security
