#pragma once

#include <string>

#include <nlohmann/json.hpp>

namespace naim::controller {

// A value for an answer. An empty text is null.
class NullableJson final {
 public:
  static nlohmann::json Text(const std::string& value);
  // A time of the database in the form of the API.
  static nlohmann::json ApiTime(const std::string& value);
};

}  // namespace naim::controller
