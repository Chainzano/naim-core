#pragma once
#include "naim/api/http/routed_request.h"
#include "naim/api/settings/control_node_settings.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"
#include <optional>
namespace naim::controller {
std::optional<HttpResponse> HandleEmailRequest(const std::string &db_path,
                                               AuthSupportService &auth,
                                               const ControlNodeSettings &settings,
                                               const RoutedRequest &routed);
}
