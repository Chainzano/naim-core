#pragma once

#include <exception>
#include <string>

namespace naim::office {

// An HTTP error of the office API: status, code and message.
class OfficeApiError final : public std::exception {
 public:
  OfficeApiError(int status, std::string code, std::string message);

  const char* what() const noexcept override;
  int status() const;
  const std::string& code() const;
  const std::string& message() const;

 private:
  int status_;
  std::string code_;
  std::string message_;
};

}  // namespace naim::office
