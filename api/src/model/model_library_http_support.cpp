#include "naim/api/model/model_library_http_support.h"

#include "naim/control/infra/controller_composition_support.h"
#include "naim/http/http_message_support.h"

namespace naim::controller {

ModelLibraryHttpSupport::ModelLibraryHttpSupport(
    const ModelLibraryService& model_library_service)
    : model_library_service_(model_library_service) {}

HttpResponse ModelLibraryHttpSupport::build_json_response(
    int status_code,
    const nlohmann::json& payload,
    const std::map<std::string, std::string>& headers) const {
  return naim::controller::HttpMessageSupport::BuildJsonResponse(
      status_code,
      payload,
      headers);
}

const ModelLibraryService& ModelLibraryHttpSupport::model_library_service() const {
  return model_library_service_;
}

}  // namespace naim::controller
