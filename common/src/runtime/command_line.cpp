#include "naim/runtime/command_line.h"

namespace naim {

namespace {

constexpr int kFirstOptionIndex = 2;

}  // namespace

CommandLine::CommandLine(int argc, char** argv) {
  args_.reserve(static_cast<std::size_t>(argc));
  for (int index = 0; index < argc; ++index) {
    args_.emplace_back(argv[index] == nullptr ? "" : argv[index]);
  }
}

std::optional<std::string> CommandLine::FindOptionValue(const char* name) const {
  for (std::size_t index = kFirstOptionIndex; index < args_.size(); ++index) {
    if (args_[index] == name && index + 1 < args_.size()) {
      return args_[index + 1];
    }
  }
  return std::nullopt;
}

std::optional<int> CommandLine::FindIntOption(const char* name) const {
  const auto value = FindOptionValue(name);
  if (!value.has_value()) {
    return std::nullopt;
  }
  return std::stoi(*value);
}

}  // namespace naim
