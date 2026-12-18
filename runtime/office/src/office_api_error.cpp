#include "naim/runtime/office/office_api_error.h"

#include <utility>

namespace naim::office {

OfficeApiError::OfficeApiError(int status, std::string code, std::string message)
    : status_(status), code_(std::move(code)), message_(std::move(message)) {}

const char* OfficeApiError::what() const noexcept { return message_.c_str(); }

int OfficeApiError::status() const { return status_; }

const std::string& OfficeApiError::code() const { return code_; }

const std::string& OfficeApiError::message() const { return message_; }

}  // namespace naim::office
