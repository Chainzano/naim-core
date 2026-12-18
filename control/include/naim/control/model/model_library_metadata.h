#pragma once
#include <memory>
#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <string>
namespace naim::controller {
class ModelLibraryMetadata {
public:
  explicit ModelLibraryMetadata(const std::string &database);
  void Apply(nlohmann::json &items);
  nlohmann::json Update(const std::string &model_id, int revision,
                        const nlohmann::json &metadata);

private:
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db_{nullptr,
                                                         sqlite3_close};
};
} // namespace naim::controller
