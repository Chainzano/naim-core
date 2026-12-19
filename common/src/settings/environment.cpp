#include "naim/settings/environment.h"

#include <cstdlib>
#include <utility>

namespace naim {

Environment Environment::OfProcess() {
  Environment environment({});
  environment.reads_process_ = true;
  return environment;
}

Environment::Environment(std::map<std::string, std::string> values) {
  for (auto& [name, value] : values) {
    values_.emplace(name, std::move(value));
  }
}

std::optional<std::string> Environment::Find(const std::string& name) const {
  if (const auto found = values_.find(name); found != values_.end()) {
    return found->second;
  }
  const char* value = reads_process_ ? std::getenv(name.c_str()) : nullptr;
  return value == nullptr ? std::nullopt : std::make_optional<std::string>(value);
}

std::string Environment::Text(const std::string& name, const std::string& fallback) const {
  const auto value = Find(name);
  return value && !value->empty() ? *value : fallback;
}

void Environment::SetDefault(const std::string& name, std::string value) {
  if (!Find(name)) {
    Set(name, std::move(value));
  }
}

void Environment::Set(const std::string& name, std::string value) {
  values_[name] = std::move(value);
}

void Environment::Remove(const std::string& name) { values_[name] = std::nullopt; }

}  // namespace naim
