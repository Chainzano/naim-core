#pragma once
#include <filesystem>
#include <string>

namespace naim::execution::detail {
// Windows paths use UTF-8 at JSON and SQLite boundaries. POSIX keeps its
// native bytes, including filenames that are not valid Unicode.
inline std::string path_bytes(const std::filesystem::path &path) {
#if defined(_WIN32)
  const auto bytes = path.generic_u8string();
  return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
#else
  return path.generic_string();
#endif
}
inline std::filesystem::path path_from_bytes(const std::string &bytes) {
#if defined(_WIN32)
  return std::filesystem::path(
             std::u8string(reinterpret_cast<const char8_t *>(bytes.data()),
                           bytes.size()))
      .make_preferred();
#else
  return std::filesystem::path(bytes);
#endif
}
inline std::string native_path_bytes(const std::filesystem::path &path) {
#if defined(_WIN32)
  const auto bytes = path.u8string();
  return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
#else
  return path.native();
#endif
}
} // namespace naim::execution::detail
