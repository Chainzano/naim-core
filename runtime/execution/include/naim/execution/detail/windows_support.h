#pragma once
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>
#include <windows.h>

namespace naim::execution::detail::windows {
class Handle final {
public:
  Handle() = default;
  explicit Handle(HANDLE value) : value_(value) {}
  ~Handle() { reset(); }
  Handle(const Handle &) = delete;
  Handle &operator=(const Handle &) = delete;
  Handle(Handle &&other) noexcept : value_(other.release()) {}
  Handle &operator=(Handle &&other) noexcept {
    if (this != &other)
      reset(other.release());
    return *this;
  }
  HANDLE get() const { return value_; }
  explicit operator bool() const {
    return value_ && value_ != INVALID_HANDLE_VALUE;
  }
  HANDLE release() { return std::exchange(value_, INVALID_HANDLE_VALUE); }
  void reset(HANDLE next = INVALID_HANDLE_VALUE) {
    if (*this)
      CloseHandle(value_);
    value_ = next;
  }

private:
  HANDLE value_ = INVALID_HANDLE_VALUE;
};
[[noreturn]] void fail(const char *operation, DWORD code = GetLastError());
std::wstring wide(const std::string &text);
std::string utf8(const std::wstring &text);
std::string current_user_sid();
std::string token_user_sid(HANDLE token);
std::filesystem::path final_path(HANDLE file);
BY_HANDLE_FILE_INFORMATION information(HANDLE file);
std::string identity(HANDLE file);
std::string nonce();
std::filesystem::path system_directory();
bool path_within(const std::filesystem::path &path,
                 const std::filesystem::path &root);
bool same_path(const std::filesystem::path &left,
               const std::filesystem::path &right);

class PrivateSecurity final {
public:
  PrivateSecurity();
  ~PrivateSecurity();
  PrivateSecurity(const PrivateSecurity &) = delete;
  SECURITY_ATTRIBUTES *attributes() { return &attributes_; }
  PSECURITY_DESCRIPTOR descriptor() const { return descriptor_; }

private:
  PSECURITY_DESCRIPTOR descriptor_ = nullptr;
  SECURITY_ATTRIBUTES attributes_{};
};
class FileLock final {
public:
  explicit FileLock(const std::filesystem::path &path, bool wait = true);
  explicit operator bool() const { return owned_; }

private:
  Handle file_;
  bool owned_ = false;
};
void secure(HANDLE file);
void require_private(HANDLE file);
void private_directory(const std::filesystem::path &path);
// Each component is opened relative to a pinned directory. Reparse points,
// streams and device names are rejected. The handle never follows a link.
Handle open_relative(HANDLE parent, const std::wstring &name,
                     ACCESS_MASK access, bool directory, bool create = false,
                     bool exclusive = false, bool allow_missing = false,
                     bool delete_share = false, bool write_share = false);
Handle open_directory(const std::filesystem::path &path,
                      ACCESS_MASK access = FILE_LIST_DIRECTORY | READ_CONTROL);
void write_all(HANDLE file, const char *bytes, std::size_t count);
void rename_relative(HANDLE file, HANDLE parent, const std::wstring &name,
                     bool replace);
void remove_handle(HANDLE file);
std::wstring quote_argument(const std::wstring &argument);
void spawn_detached(const std::filesystem::path &executable,
                    const std::vector<std::string> &arguments,
                    const std::filesystem::path &directory,
                    const std::map<std::string, std::string> &environment,
                    bool inherit_environment = false);
} // namespace naim::execution::detail::windows
#endif
