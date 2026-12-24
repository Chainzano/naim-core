#include "hands_cgroup.h"

#include <array>
#include <charconv>
#include <cstdint>
#include <fcntl.h>
#include <linux/magic.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/vfs.h>
#include <unistd.h>

namespace naim::execution::detail {
namespace {

std::string read_limit(int directory, const char *name) {
  const TaskFileDescriptor file(
      ::openat(directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
  std::array<char, 128> buffer{};
  const auto count =
      file.value < 0 ? -1 : ::read(file.value, buffer.data(), buffer.size());
  if (count < 2 || static_cast<std::size_t>(count) == buffer.size() ||
      buffer[static_cast<std::size_t>(count - 1)] != '\n')
    throw std::invalid_argument(
        std::string("Cannot read the Hands cgroup limit ") + name);
  return std::string(buffer.data(), static_cast<std::size_t>(count - 1));
}

bool positive_number(std::string_view text) {
  std::uint64_t number = 0;
  const auto result =
      std::from_chars(text.data(), text.data() + text.size(), number);
  return result.ec == std::errc{} && result.ptr == text.data() + text.size() &&
         number != 0;
}

} // namespace

TaskFileDescriptor OpenHandsCgroup(const std::filesystem::path &path) {
  if (!path.is_absolute() || path != path.lexically_normal() ||
      path.native().find('\0') != std::string::npos ||
      std::filesystem::canonical(path) != path)
    throw std::invalid_argument(
        "NAIM_HANDS_CGROUP requires a real absolute path");
  const TaskFileDescriptor directory(
      ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  struct statfs filesystem{};
  if (directory.value < 0 || ::fstatfs(directory.value, &filesystem) != 0 ||
      filesystem.f_type != CGROUP2_SUPER_MAGIC)
    throw std::invalid_argument(
        "NAIM_HANDS_CGROUP requires a cgroup v2 directory");

  const auto cpu = read_limit(directory.value, "cpu.max");
  const auto separator = cpu.find(' ');
  const std::string_view fields(cpu);
  if (separator == std::string::npos ||
      !positive_number(fields.substr(0, separator)) ||
      !positive_number(fields.substr(separator + 1)) ||
      !positive_number(read_limit(directory.value, "memory.max")) ||
      !positive_number(read_limit(directory.value, "pids.max")))
    throw std::invalid_argument(
        "The Hands cgroup requires finite CPU, memory and PID limits");

  TaskFileDescriptor processes(::openat(directory.value, "cgroup.procs",
                                        O_WRONLY | O_CLOEXEC | O_NOFOLLOW));
  if (processes.value < 0)
    throw std::invalid_argument(
        "Hands cannot write to the delegated cgroup.procs file");
  return processes;
}

} // namespace naim::execution::detail
