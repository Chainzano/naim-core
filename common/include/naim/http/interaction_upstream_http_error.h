#pragma once

#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

namespace naim::controller {

class InteractionUpstreamHttpError : public std::runtime_error {
 public:
  InteractionUpstreamHttpError(int status_code, std::string response_body);

  int status_code() const noexcept;
  const std::string& code() const noexcept;
  const std::string& user_message() const noexcept;
  bool retryable() const noexcept;
  const nlohmann::json& details() const noexcept;

 private:
  int status_code_;
  std::string code_;
  std::string user_message_;
  bool retryable_;
  nlohmann::json details_;
};

}  // namespace naim::controller
