#pragma once

#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

namespace naim::controller {

// A refused campus request: the HTTP status, an error code and details.
class CampusRequestError final : public std::runtime_error {
 public:
  CampusRequestError(int status, std::string code, const std::string& message,
                     nlohmann::json details = nullptr);

  int status() const;
  const std::string& code() const;
  const nlohmann::json& details() const;

 private:
  int status_;
  std::string code_;
  nlohmann::json details_;
};

}  // namespace naim::controller
