#include "naim/execution/baseline_store.h"
#include "naim/execution/detail/task_file_descriptor.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <memory>
#include <openssl/evp.h>
#include <stdexcept>
#include <zlib.h>
#if defined(_WIN32)
#include "naim/execution/detail/windows_support.h"
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace naim::execution {
namespace {
void key(const std::string &sha) {
  if (sha.size() != 64 ||
      sha.find_first_not_of("0123456789abcdef") != std::string::npos)
    throw std::invalid_argument("A baseline requires an exact SHA-256 key");
}
class Digest final {
public:
  Digest() : context_(EVP_MD_CTX_new(), EVP_MD_CTX_free) {
    if (!context_ ||
        EVP_DigestInit_ex(context_.get(), EVP_sha256(), nullptr) != 1)
      throw std::runtime_error("Baseline checksum initialization failed");
  }
  void Add(const void *bytes, std::size_t count) {
    if (EVP_DigestUpdate(context_.get(), bytes, count) != 1)
      throw std::runtime_error("Baseline checksum update failed");
  }
  std::string Finish() {
    std::array<unsigned char, EVP_MAX_MD_SIZE> bytes{};
    unsigned count = 0;
    if (EVP_DigestFinal_ex(context_.get(), bytes.data(), &count) != 1)
      throw std::runtime_error("Baseline checksum completion failed");
    std::string result;
    constexpr char hex[] = "0123456789abcdef";
    for (unsigned index = 0; index < count; ++index) {
      result += hex[bytes[index] >> 4];
      result += hex[bytes[index] & 15];
    }
    return result;
  }

private:
  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context_;
};
struct Zip final {
  gzFile file = nullptr;
  ~Zip() {
    if (file)
      gzclose(file);
  }
  void Close() {
    const auto old = file;
    file = nullptr;
    if (gzclose(old) != Z_OK)
      throw std::runtime_error("Baseline compression stream did not close");
  }
};
void active(const BaselineStoragePolicy &policy) {
  if (policy.cancellation.stop_requested())
    throw std::runtime_error("Baseline preparation was cancelled");
}
} // namespace
BaselineStore::BaselineStore(std::filesystem::path folder,
                             BaselineStoragePolicy policy)
    : folder_(std::move(folder)), policy_(std::move(policy)) {
#if !defined(_WIN32)
  if (!folder_.is_absolute() || folder_ != folder_.lexically_normal() ||
      folder_.native().find('\0') != std::string::npos || !policy_.file_bytes ||
      !policy_.compressed_bytes)
    throw std::invalid_argument(
        "Baseline storage needs a private folder and bounded policy");
  if (::mkdir(folder_.c_str(), 0700) != 0 && errno != EEXIST)
    throw std::runtime_error("The private baseline folder cannot be created");
  struct stat metadata{};
  if (::lstat(folder_.c_str(), &metadata) != 0 || !S_ISDIR(metadata.st_mode) ||
      metadata.st_uid != ::geteuid() || (metadata.st_mode & 0077) != 0 ||
      std::filesystem::canonical(folder_) != folder_)
    throw std::invalid_argument(
        "Baseline storage must stay in private owner control");
#else
  if (!policy_.file_bytes || !policy_.compressed_bytes)
    throw std::invalid_argument("Baseline storage needs a bounded policy");
  detail::windows::private_directory(folder_);
#endif
}
std::uintmax_t BaselineStore::stored_bytes() {
  if (!stored_) {
    std::uintmax_t count = 0;
    TaskFile::visit(
        folder_, ".", {},
        [&](const auto &, bool directory, std::uintmax_t size, std::size_t) {
          if (!directory) {
            if (size > policy_.compressed_bytes -
                           std::min(count, policy_.compressed_bytes))
              throw std::runtime_error(
                  "Baseline storage exceeds its byte policy");
            count += size;
          }
          return false;
        });
    stored_ = count;
  }
  return *stored_;
}
std::uintmax_t BaselineStore::StoredBytes() {
  std::lock_guard lock(mutex_);
  return stored_bytes();
}
void BaselineStore::Capture(const TaskFile &file, const std::string &sha,
                            std::uintmax_t size) {
  std::lock_guard lock(mutex_);
  key(sha);
  active(policy_);
  if (size > policy_.file_bytes || file.size() != size)
    throw std::runtime_error(
        "The baseline source exceeds its size policy or changed");
  const auto name = sha + ".gz";
  if (TaskFile::exists(folder_, name, {})) {
    read(sha, size, size, false);
    return;
  }
#if !defined(_WIN32)
  const auto used = stored_bytes();
  const auto path = folder_ / name;
  detail::TaskFileDescriptor output(
      ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
             0600));
  if (output.value < 0)
    throw std::runtime_error("The new baseline cannot be created");
  try {
    detail::TaskFileDescriptor source(
        ::open(file.descriptor_path().c_str(), O_RDONLY | O_CLOEXEC));
    detail::TaskFileDescriptor duplicate(
        ::fcntl(output.value, F_DUPFD_CLOEXEC, 0));
    if (source.value < 0 || duplicate.value < 0)
      throw std::runtime_error("The pinned baseline source cannot be read");
    Zip zip{::gzdopen(duplicate.value, "wb1")};
    if (!zip.file)
      throw std::runtime_error("Baseline compression cannot start");
    duplicate.value = -1;
    Digest digest;
    std::array<char, 65536> buffer{};
    std::uintmax_t count = 0;
    for (;;) {
      active(policy_);
      const auto bytes = ::read(source.value, buffer.data(), buffer.size());
      if (bytes < 0 && errno == EINTR)
        continue;
      if (bytes < 0)
        throw std::runtime_error(
            "The pinned baseline source could not be read");
      if (!bytes)
        break;
      if (static_cast<std::uintmax_t>(bytes) > size - std::min(size, count))
        throw std::runtime_error(
            "The baseline source changed while it was captured");
      const auto available = std::filesystem::space(folder_).available;
      if (available < policy_.reserve_bytes ||
          available - policy_.reserve_bytes < buffer.size() * 2)
        throw std::runtime_error(
            "Baseline storage cannot preserve the free disk reserve");
      digest.Add(buffer.data(), bytes);
      if (::gzwrite(zip.file, buffer.data(), static_cast<unsigned>(bytes)) !=
          bytes)
        throw std::runtime_error("The baseline could not be compressed");
      count += bytes;
    }
    if (count != size || digest.Finish() != sha)
      throw std::runtime_error(
          "The baseline bytes differ from the captured source manifest");
    zip.Close();
    struct stat metadata{};
    if (::fstat(output.value, &metadata) != 0 || metadata.st_size < 0 ||
        static_cast<std::uintmax_t>(metadata.st_size) >
            policy_.compressed_bytes - used)
      throw std::runtime_error("Baseline storage exceeds its byte policy");
    if (::fsync(output.value) != 0)
      throw std::runtime_error("The baseline bytes could not be retained");
    detail::TaskFileDescriptor directory(
        ::open(folder_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (directory.value < 0 || ::fsync(directory.value) != 0)
      throw std::runtime_error("The baseline folder could not be retained");
    stored_ = used + static_cast<std::uintmax_t>(metadata.st_size);
  } catch (...) {
    ::unlink(path.c_str()); // Only the new unpublished baseline from this call.
    throw;
  }
#else
  namespace win = detail::windows;
  const auto used = stored_bytes();
  auto directory = win::open_directory(folder_);
  auto output = win::open_relative(directory.get(), win::wide(name),
                                   GENERIC_WRITE | GENERIC_READ | DELETE, false,
                                   true, true);
  try {
    HANDLE duplicate = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), output.get(), GetCurrentProcess(),
                         &duplicate, 0, FALSE, DUPLICATE_SAME_ACCESS))
      win::fail("The baseline output could not be copied");
    win::Handle duplicated(duplicate);
    detail::TaskFileDescriptor descriptor(
        ::_open_osfhandle(reinterpret_cast<intptr_t>(duplicated.get()),
                          _O_BINARY | _O_WRONLY | _O_NOINHERIT));
    if (descriptor.value < 0)
      throw std::runtime_error("The baseline output descriptor is unavailable");
    duplicated.release();
    Zip zip{::gzdopen(descriptor.value, "wb1")};
    if (!zip.file)
      throw std::runtime_error("Baseline compression cannot start");
    descriptor.value = -1;
    detail::TaskFileDescriptor source(file.duplicate_descriptor());
    Digest digest;
    std::array<char, 65536> buffer{};
    std::uintmax_t count = 0;
    for (;;) {
      active(policy_);
      const auto bytes = ::_read(source.value, buffer.data(),
                                 static_cast<unsigned>(buffer.size()));
      if (bytes < 0)
        throw std::runtime_error(
            "The pinned baseline source could not be read");
      if (!bytes)
        break;
      if (static_cast<std::uintmax_t>(bytes) > size - std::min(count, size))
        throw std::runtime_error("The baseline source changed during capture");
      const auto available = std::filesystem::space(folder_).available;
      if (available < policy_.reserve_bytes ||
          available - policy_.reserve_bytes < buffer.size() * 2)
        throw std::runtime_error(
            "Baseline storage cannot preserve the free disk reserve");
      digest.Add(buffer.data(), bytes);
      if (::gzwrite(zip.file, buffer.data(), bytes) != bytes)
        throw std::runtime_error("The baseline could not be compressed");
      count += bytes;
    }
    if (count != size || digest.Finish() != sha)
      throw std::runtime_error(
          "The baseline bytes differ from the source manifest");
    zip.Close();
    const auto metadata = win::information(output.get());
    const auto stored_size =
        (static_cast<std::uintmax_t>(metadata.nFileSizeHigh) << 32) |
        metadata.nFileSizeLow;
    if (stored_size >
        policy_.compressed_bytes - std::min(used, policy_.compressed_bytes))
      throw std::runtime_error("Baseline storage exceeds its byte policy");
    if (!FlushFileBuffers(output.get()))
      win::fail("The baseline bytes could not be retained");
    stored_ = used + stored_size;
  } catch (...) {
    win::remove_handle(output.get());
    throw;
  }
#endif
}
std::string BaselineStore::read(const std::string &sha, std::uintmax_t size,
                                std::uintmax_t limit, bool retain) {
  key(sha);
  active(policy_);
  if (size > policy_.file_bytes || size > limit)
    throw std::runtime_error(
        "The retained baseline exceeds the requested view policy");
  TaskFile compressed(folder_, sha + ".gz", {});
  if (compressed.size() > policy_.compressed_bytes)
    throw std::runtime_error(
        "The retained baseline exceeds its storage policy");
  detail::TaskFileDescriptor input(compressed.duplicate_descriptor());
  struct Inflate {
    z_stream stream{};
    Inflate() {
      if (::inflateInit2(&stream, 15 + 16) != Z_OK)
        throw std::runtime_error("Baseline decompression cannot start");
    }
    ~Inflate() { ::inflateEnd(&stream); }
  } zip;
  Digest digest;
  std::array<unsigned char, 65536> source{}, buffer{};
  std::uintmax_t count = 0;
  std::string result;
  if (retain)
    result.reserve(size);
  for (;;) {
    active(policy_);
    if (!zip.stream.avail_in) {
#if defined(_WIN32)
      const auto bytes = ::_read(input.value, source.data(),
                                 static_cast<unsigned>(source.size()));
#else
      const auto bytes = ::read(input.value, source.data(), source.size());
      if (bytes < 0 && errno == EINTR)
        continue;
#endif
      if (bytes <= 0)
        throw std::runtime_error(
            "The retained baseline is incomplete or damaged");
      zip.stream.next_in = source.data();
      zip.stream.avail_in = static_cast<uInt>(bytes);
    }
    zip.stream.next_out = buffer.data();
    zip.stream.avail_out = static_cast<uInt>(buffer.size());
    const auto status = ::inflate(&zip.stream, Z_NO_FLUSH);
    if (status != Z_OK && status != Z_STREAM_END)
      throw std::runtime_error(
          "The retained baseline is incomplete or damaged");
    const auto bytes = buffer.size() - zip.stream.avail_out;
    if (bytes > size - std::min(count, size))
      throw std::runtime_error("The retained baseline exceeds its source size");
    digest.Add(buffer.data(), bytes);
    count += bytes;
    if (retain)
      result.append(reinterpret_cast<const char *>(buffer.data()), bytes);
    if (status == Z_STREAM_END) {
      // Require one complete gzip member, including its trailer. The gzread
      // convenience API can return all source bytes before a truncated trailer.
      if (zip.stream.avail_in || zip.stream.total_in != compressed.size())
        throw std::runtime_error("The retained baseline has trailing bytes");
      break;
    }
  }
  if (count != size || digest.Finish() != sha)
    throw std::runtime_error(
        "The retained baseline does not match its source manifest");
  return result;
}
std::string BaselineStore::Read(const std::string &sha, std::uintmax_t size,
                                std::uintmax_t limit) {
  std::lock_guard lock(mutex_);
  return read(sha, size, limit, true);
}
} // namespace naim::execution
