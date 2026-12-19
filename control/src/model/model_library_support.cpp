#include "naim/control/model/model_library_support.h"

#include "naim/control/infra/controller_time_support.h"

namespace naim::controller {

ModelLibrarySupport::ModelLibrarySupport(
    const naim::controller::ControllerRequestSupport& request_support)
    : request_support_(request_support) {}

std::string ModelLibrarySupport::utc_now_sql_timestamp() const {
  return naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
}

}  // namespace naim::controller
