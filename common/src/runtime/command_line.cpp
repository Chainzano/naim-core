#include "naim/runtime/command_line.h"
#include <fstream>
#include <sstream>

namespace naim {

namespace {

constexpr int kFirstOptionIndex = 2;

}  // namespace

CommandLine::CommandLine(int argc, char** argv) {
  args_.reserve(static_cast<std::size_t>(argc));
  for (int index = 0; index < argc; ++index) {
    args_.emplace_back(argv[index] == nullptr ? "" : argv[index]);
  }
  if (argc > 1 && argv[1] != nullptr) {
    command_ = argv[1];
  }
}

bool CommandLine::HasCommand() const {
  return !command_.empty();
}

const std::string& CommandLine::command() const {
  return command_;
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

std::optional<std::string> CommandLine::Argument(std::size_t index) const {
  const std::size_t position = kFirstOptionIndex + index;
  if (position >= args_.size() || args_[position].starts_with("--")) {
    return std::nullopt;
  }
  return args_[position];
}

bool CommandLine::HasFlag(const char* name) const {
  for (std::size_t index = kFirstOptionIndex; index < args_.size(); ++index) {
    if (args_[index] == name) {
      return true;
    }
  }
  return false;
}

std::string CommandLine::ReadTextFile(const std::string& path) {
  std::ifstream input(path);
  if (!input.is_open()) {
    throw std::runtime_error("failed to read file '" + path + "'");
  }
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

std::string CommandLine::Trim(std::string value) {
  std::size_t start = 0;
  while (start < value.size() &&
         std::isspace(static_cast<unsigned char>(value[start])) != 0) {
    ++start;
  }
  std::size_t end = value.size();
  while (end > start &&
         std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
    --end;
  }
  return value.substr(start, end - start);
}

}  // namespace naim::controller
