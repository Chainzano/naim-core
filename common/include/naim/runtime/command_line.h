#pragma once
#include <optional>
#include <string>
#include <vector>

namespace naim {
class CommandLine {
public:
  CommandLine(int argc, char** argv);

  bool HasCommand() const;
  bool HasFlag(const char* name) const;

  const std::string& command() const;

  virtual void PrintUsage(std::ostream& output) const = 0;

protected:
  std::optional<std::string> FindOptionValue(const char* name) const;
  std::optional<int> FindIntOption(const char* name) const;

  static std::string ReadTextFile(const std::string& path);
  static std::string Trim(std::string value);

private:
  std::vector<std::string> args_;
  std::string command_;
};

}  // namespace naim
