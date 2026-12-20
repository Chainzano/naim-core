#pragma once
#include <optional>
#include <ostream>
#include <string>
#include <vector>

namespace naim {
class CommandLine {
public:
  CommandLine(int argc, char** argv);

  virtual void PrintUsage(std::ostream& output) const = 0;

protected:
  std::optional<std::string> FindOptionValue(const char* name) const;
  std::optional<int> FindIntOption(const char* name) const;

private:
  std::vector<std::string> args_;
};

}  // namespace naim
