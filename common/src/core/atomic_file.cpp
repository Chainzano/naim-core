#include "naim/core/atomic_file.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fcntl.h>
#include <memory>
#include <stdexcept>

#if defined(_WIN32)
#include <io.h>
#include <sys/stat.h>
#else
#include <unistd.h>
#endif

#include "naim/core/platform_compat.h"

namespace naim {

void WriteLocalFileAtomically(const std::filesystem::path& path, const std::string& contents) {
  const auto parent = path.parent_path().empty() ? std::filesystem::path(".") : path.parent_path();
  std::filesystem::create_directories(parent);

  static std::atomic<unsigned long long> sequence{0};
  const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto process = naim::platform::CurrentProcessId();
  auto temporary = path;
  temporary += ".tmp-" + std::to_string(process) + "-" + std::to_string(now) + "-" +
               std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
#if defined(_WIN32)
  const int descriptor = ::_wopen(temporary.c_str(),
                                 _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY | _O_NOINHERIT,
                                 _S_IREAD | _S_IWRITE);
#else
  const int descriptor = ::open(temporary.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
#endif
  if (descriptor < 0) {
    throw std::runtime_error("failed to create a temporary file for " + path.string());
  }

  try {
#if defined(_WIN32)
    std::FILE* stream = ::_fdopen(descriptor, "wb");
#else
    std::FILE* stream = ::fdopen(descriptor, "wb");
#endif
    if (stream == nullptr) {
#if defined(_WIN32)
      ::_close(descriptor);
#else
      ::close(descriptor);
#endif
      throw std::runtime_error("failed to open a temporary file for " + path.string());
    }
    std::unique_ptr<std::FILE, decltype(&std::fclose)> output(stream, std::fclose);
    if (std::fwrite(contents.data(), 1, contents.size(), output.get()) != contents.size() ||
        std::fflush(output.get()) != 0) {
      throw std::runtime_error("failed to write the file " + path.string());
    }
#if defined(_WIN32)
    const int sync_result = ::_commit(descriptor);
#else
    const int sync_result = ::fsync(descriptor);
#endif
    if (sync_result != 0 || std::fclose(output.release()) != 0) {
      throw std::runtime_error("failed to sync the file " + path.string());
    }
    std::filesystem::rename(temporary, path);
#if !defined(_WIN32)
    const int directory = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) {
      throw std::runtime_error("failed to open the directory " + parent.string());
    }
    const int directory_sync_result = ::fsync(directory);
    ::close(directory);
    if (directory_sync_result != 0) {
      throw std::runtime_error("failed to sync the directory " + parent.string());
    }
#endif
  } catch (...) {
    std::error_code ignored;
    std::filesystem::remove(temporary, ignored);
    throw;
  }
}

}  // namespace naim
