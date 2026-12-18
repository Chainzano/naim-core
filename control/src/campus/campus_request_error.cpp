#include "naim/control/campus/campus_request_error.h"

#include <utility>

namespace naim::controller {

CampusRequestError::CampusRequestError(int status, std::string code, const std::string& message,
                                       nlohmann::json details)
    : std::runtime_error(message),
      status_(status),
      code_(std::move(code)),
      details_(std::move(details)) {}

int CampusRequestError::status() const { return status_; }

const std::string& CampusRequestError::code() const { return code_; }

const nlohmann::json& CampusRequestError::details() const { return details_; }

}  // namespace naim::controller
