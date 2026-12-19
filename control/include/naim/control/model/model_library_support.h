#pragma once

#include <map>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/infra/controller_request_support.h"

namespace naim::controller {

class ModelLibrarySupport final {
 public:
  explicit ModelLibrarySupport(
      const naim::controller::ControllerRequestSupport& request_support);

  std::string utc_now_sql_timestamp() const;

 private:
  const naim::controller::ControllerRequestSupport& request_support_;
};

}  // namespace naim::controller
