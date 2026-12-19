#pragma once

#include <map>
#include <optional>
#include <string>

namespace naim {

// The variables that a program gives its settings loader. The values of this
// object have priority over the variables of the process.
class Environment final {
 public:
  // The variables of the process.
  static Environment OfProcess();
  // Only these values. The variables of the process are not read.
  explicit Environment(std::map<std::string, std::string> values);

  // The value of a variable that is set. It can be empty.
  std::optional<std::string> Find(const std::string& name) const;
  // The value, or `fallback` when the variable is not set or is empty.
  std::string Text(const std::string& name, const std::string& fallback = {}) const;

  // Gives a value to a variable that is not set.
  void SetDefault(const std::string& name, std::string value);
  void Set(const std::string& name, std::string value);
  void Remove(const std::string& name);

 private:
  std::map<std::string, std::optional<std::string>> values_;
  bool reads_process_ = false;
};

}  // namespace naim
